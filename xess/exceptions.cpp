#include "exceptions.hpp"
#include "win32.hpp"

#include <algorithm>
#include <alloca.h>
#include <atomic>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

// Structured exceptions and Microsoft C++ exceptions for the hosted DLLs. As on Windows, a throw first
// searches the stack for a handler, then walks it again to run destructors. Everything about an exception
// (its record, its object, its Exception node) lives on the stack of the throw, and a catch block runs
// deeper than that, so nothing here allocates and "deeper than" tells what is already finished.
namespace sotr::host {
[[noreturn]] void throwCxx(const Context* caller, void* object, const void* throwInfo);
namespace {
struct Exception;
struct Guard;
// What the stand-in side pushes for each call back into a DLL. The walk finds it at the return address.
struct Call {
    const Context* resume; // The frame that logically called: where the walk goes on. Null: it ends here.
    uint32_t scope;        // The progress of that frame, see Dispatch::scope.
    bool sealed;           // C++ forbids an exception to leave this call.
};
static_assert(offsetof(Call, resume) == 0);
} // namespace

extern "C" {
[[gnu::visibility("hidden")]] uint64_t sotr_call(const Call*, const void* function, const uint64_t* arguments);
[[gnu::visibility("hidden")]] extern const char sotr_call_return[];
[[gnu::visibility("hidden"), noreturn]] void sotr_load_context(const Context*);
[[gnu::visibility("hidden")]] extern const char __ehdr_start[]; // The start of this library, from the linker.
}
// sotr_save_context: fills the Context right above its return address with the registers of the stub's caller.
// sotr_call: Microsoft's calling convention with four arguments and the registers of the resumed frame, for
// funclets. It leaves the Call at 32(%rsp), where the walk picks it up.
asm(R"(.pushsection .text
.hidden sotr_save_context
.globl sotr_save_context
.type sotr_save_context,@function
sotr_save_context:
    mov %rax,0x80(%rsp)
    mov %rcx,0x88(%rsp)
    mov %rdx,0x90(%rsp)
    mov %rbx,0x98(%rsp)
    lea 0x4E8(%rsp),%rax
    mov %rax,0xA0(%rsp)
    mov %rbp,0xA8(%rsp)
    mov %rsi,0xB0(%rsp)
    mov %rdi,0xB8(%rsp)
    mov %r8,0xC0(%rsp)
    mov %r9,0xC8(%rsp)
    mov %r10,0xD0(%rsp)
    mov %r11,0xD8(%rsp)
    mov %r12,0xE0(%rsp)
    mov %r13,0xE8(%rsp)
    mov %r14,0xF0(%rsp)
    mov %r15,0xF8(%rsp)
    mov 0x4E0(%rsp),%rax
    mov %rax,0x100(%rsp)
    movl $0x10000B,0x38(%rsp)
    stmxcsr 0x3C(%rsp)
    movaps %xmm0,0x1A8(%rsp)
    movaps %xmm1,0x1B8(%rsp)
    movaps %xmm2,0x1C8(%rsp)
    movaps %xmm3,0x1D8(%rsp)
    movaps %xmm4,0x1E8(%rsp)
    movaps %xmm5,0x1F8(%rsp)
    movaps %xmm6,0x208(%rsp)
    movaps %xmm7,0x218(%rsp)
    movaps %xmm8,0x228(%rsp)
    movaps %xmm9,0x238(%rsp)
    movaps %xmm10,0x248(%rsp)
    movaps %xmm11,0x258(%rsp)
    movaps %xmm12,0x268(%rsp)
    movaps %xmm13,0x278(%rsp)
    movaps %xmm14,0x288(%rsp)
    movaps %xmm15,0x298(%rsp)
    ret
.size sotr_save_context,.-sotr_save_context

.macro sotr_load_kept from
    mov 0x90(\from),%rbx
    mov 0xA0(\from),%rbp
    mov 0xA8(\from),%rsi
    mov 0xB0(\from),%rdi
    mov 0xD8(\from),%r12
    mov 0xE0(\from),%r13
    mov 0xE8(\from),%r14
    mov 0xF0(\from),%r15
    movaps 0x200(\from),%xmm6
    movaps 0x210(\from),%xmm7
    movaps 0x220(\from),%xmm8
    movaps 0x230(\from),%xmm9
    movaps 0x240(\from),%xmm10
    movaps 0x250(\from),%xmm11
    movaps 0x260(\from),%xmm12
    movaps 0x270(\from),%xmm13
    movaps 0x280(\from),%xmm14
    movaps 0x290(\from),%xmm15
.endm

.hidden sotr_load_context
.globl sotr_load_context
.type sotr_load_context,@function
sotr_load_context:
    mov %rdi,%rcx
    sotr_load_kept %rcx
    mov 0x78(%rcx),%rax
    mov 0xF8(%rcx),%rdx
    mov 0x98(%rcx),%rsp
    jmp *%rdx
.size sotr_load_context,.-sotr_load_context

.hidden sotr_call
.globl sotr_call
.type sotr_call,@function
sotr_call:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    sub $0x28,%rsp
    mov %rdi,0x20(%rsp)
    mov %rsi,%rax
    mov %rdx,%r10
    mov (%rdi),%r11
    mov (%r10),%rcx
    mov 8(%r10),%rdx
    mov 16(%r10),%r8
    mov 24(%r10),%r9
    test %r11,%r11
    jz 1f
    sotr_load_kept %r11
1:  call *%rax
.hidden sotr_call_return
.globl sotr_call_return
sotr_call_return:
    add $0x28,%rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret
.size sotr_call,.-sotr_call
.popsection)");

namespace {
enum : uint32_t {
    noncontinuable = 1,
    unwinding = 2,
    exitUnwind = 4,
    targetUnwind = 0x20,
    cxxCode = 0xE06D7363,   // "msc"
    catchCode = 0x80000029, // STATUS_UNWIND_CONSOLIDATE: the unwind ends in a catch block. Parameter 0: a Catch.
    cxxMagic = 0x19930520
};
enum : int { continueExecution = 0, continueSearch = 1 };

// EXCEPTION_RECORD. C++ exceptions: the magic number, the object, its ThrowInfo and what that is relative to.
struct Record {
    uint32_t code, flags;
    Record* inner;
    uint64_t address;
    uint32_t count;
    uint64_t parameter[15];

    bool cxx() const { return code == cxxCode && count >= 4 && parameter[0] - cxxMagic <= 2 && parameter[2]; }
    void* object() const { return reinterpret_cast<void*>(parameter[1]); }
};
// DISPATCHER_CONTEXT, what a language handler learns about the frame.
struct Dispatch {
    uint64_t pc;
    const uint8_t* base;
    const RuntimeFunction* function;
    uint64_t frame, targetPc;
    const Context* context; // The registers of the frame itself, in both phases.
    const void* handler;
    const uint32_t* data;
    void* history;
    // How far the frame got before it called what is walked now. __C_specific_handler: the first scope that
    // still counts. C++: 1 + the first state of the try block whose catch block is running, or 0.
    uint32_t scope, fill;
};
using LanguageHandler = int(MSABI*)(Record*, uint64_t frame, const Context*, Dispatch*);

struct ThrowInfo {
    uint32_t attributes, destroy, compatible, catchables;
};
struct Catchable {
    uint32_t properties, type;
    int32_t member, base, inBase;
    uint32_t size, copy;
};
enum : uint32_t { simpleType = 1, byReferenceOnly = 2, virtualBase = 4 };

// One thrown exception, from its throw until its handler ends.
struct Exception {
    Exception* previous;
    const Record* record;
    bool caught;
};
struct Guard {
    Guard* previous;
    ExceptionPointers* keep; // Where attempt() wants the exception. Null for guarded().
    jmp_buf jump;
};
struct Thread {
    Guard* guard;
    Exception* exceptions; // The newest, and deepest in the stack, first.
};
constinit thread_local Thread thread{};

template <class T = void>
T* at(const void* base, uint64_t offset) {
    return reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(base) + offset);
}
template <class T>
T read(const void* base, uint64_t offset = 0) {
    T value;
    std::memcpy(&value, at<const uint8_t>(base, offset), sizeof(T));
    return value;
}
uint64_t callDll(const Call& call, const void* function, uint64_t a, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
    const uint64_t arguments[]{a, b, c, d};
    return sotr_call(&call, function, arguments);
}
uint64_t bits(const void* p) {
    return reinterpret_cast<uintptr_t>(p);
}
constexpr Call sealed{nullptr, 0, true};

// Follows a "pointer to member" of the type information: the base class at a fixed offset or in a virtual base.
void* adjust(void* object, int32_t member, int32_t base, int32_t inBase) {
    uint64_t offset = member;
    if (base >= 0) offset += base + int64_t(read<int32_t>(read<const void*>(object, base), inBase));
    return at(object, offset);
}
template <class F>
const Catchable* findCatchable(const Record& record, F&& matches) {
    const void* base = at(nullptr, record.parameter[3]);
    const auto* types = at<const uint32_t>(base, at<const ThrowInfo>(nullptr, record.parameter[2])->catchables);
    for (uint32_t i = 1; i <= types[0]; i++)
        if (const auto* type = at<const Catchable>(base, types[i]); matches(*type)) return type;
    return nullptr;
}
const char* typeName(const Record& record, const Catchable& type) {
    return at<const char>(nullptr, record.parameter[3] + type.type + 16);
}

void describe(const Record& record, char (&text)[256]) {
    if (!record.cxx()) {
        std::snprintf(text, sizeof(text), "exception 0x%08X", record.code);
        return;
    }
    const Catchable* first = findCatchable(record, [](const Catchable&) { return true; });
    const Catchable* standard = findCatchable(record, [&](const Catchable& type) {
        return !std::strcmp(typeName(record, type), ".?AVexception@std@@");
    });
    const char* what = "";
    if (standard) {
        void* object = adjust(record.object(), standard->member, standard->base, standard->inBase);
        what = at<const char>(nullptr, callDll(sealed, read<void* const*>(object)[1], bits(object)));
    }
    std::snprintf(text, sizeof(text), "C++ exception %s%s%s", first ? typeName(record, *first) : "?", *what ? ": " : "", what);
}

// Ends the exceptions that started deeper in the stack than `end`. An object can belong to several of them:
// `throw;` starts a new exception with the same object.
void release(const void* end, const Exception* keep = nullptr) {
    for (Exception** link = &thread.exceptions; *link && bits(*link) < bits(end);) {
        const Exception* done = *link;
        if (done == keep) {
            link = &(*link)->previous;
            continue;
        }
        *link = done->previous;
        const Record& record = *done->record;
        if (!record.cxx()) continue;
        bool shared = false;
        for (const Exception* e = thread.exceptions; e; e = e->previous)
            shared |= e->record->cxx() && e->record->object() == record.object();
        const uint32_t destroy = at<const ThrowInfo>(nullptr, record.parameter[2])->destroy;
        if (!shared && destroy) callDll(sealed, at(nullptr, record.parameter[3] + destroy), record.parameter[1]);
    }
}
[[noreturn]] void leave(Guard* guard) {
    if (!guard) std::abort();
    thread.guard = guard;
    release(guard);
    _longjmp(guard->jump, 1);
}
[[noreturn]] void terminate(const char* reason, const Record* record = nullptr) {
    if (!record) escape(reason);
    char what[256], text[384];
    describe(*record, what);
    std::snprintf(text, sizeof(text), "%s: %s", reason, what);
    escape(text);
}

const RuntimeFunction* findFunction(const Image& image, uint64_t pc) {
    const uint32_t offset = uint32_t(pc - bits(image.base));
    auto next = std::upper_bound(image.functions.begin(), image.functions.end(), offset,
                                 [](uint32_t value, const RuntimeFunction& f) { return value < f.begin; });
    if (next == image.functions.begin() || offset >= std::prev(next)->end) return nullptr;
    return &*std::prev(next);
}

struct UnwindInfo {
    uint8_t version : 3, flags : 5;
    uint8_t prolog, codes;
    uint8_t frameRegister : 4, frameOffset : 4;
    struct {
        uint8_t offset, operation : 4, info : 4;
    } code[1];

    enum { hasHandler = 3, chained = 4 };
    const void* tail() const { return &code[(codes + 1) & ~1]; } // The chained entry, or the handler and its data.
};
// The entry that describes the rest of the function, or null when this one is its first part.
const RuntimeFunction* parentEntry(const uint8_t* base, const RuntimeFunction* function) {
    if (function->unwind & 1) return at<const RuntimeFunction>(base, function->unwind & ~1u);
    const auto* info = at<const UnwindInfo>(base, function->unwind);
    return info->flags & UnwindInfo::chained ? static_cast<const RuntimeFunction*>(info->tail()) : nullptr;
}

struct Unwound {
    uint64_t frame;      // The frame's address, as the compiler's tables count it.
    const void* handler; // Null: this function has no language handler.
    const uint32_t* data;
};
// Restores what the function saved and moves `context` to its caller. There is no search for a half finished
// epilog: a walk only meets return addresses, and an epilog that starts there has undone nothing yet.
Unwound unwindFrame(const uint8_t* base, const RuntimeFunction* function, Context& context) {
    if (!function) { // A leaf function: only its return address is on the stack.
        context.rip = read<uint64_t>(nullptr, context.reg[RSP]);
        context.reg[RSP] += 8;
        return {};
    }
    Unwound result{context.reg[RSP], nullptr, nullptr};
    uint64_t reached = context.rip - bits(base) - function->begin; // Codes of later prolog instructions do not count.
    bool inProlog = false, first = true;
    for (;; first = false, reached = ~0ull) {
        if (function->unwind & 1) {
            function = parentEntry(base, function);
            continue;
        }
        const auto& info = *at<const UnwindInfo>(base, function->unwind);
        if (first) {
            inProlog = reached < info.prolog && !(info.flags & UnwindInfo::chained);
            bool hasFrame = info.frameRegister && !inProlog;
            for (int i = 0; info.frameRegister && i < info.codes; i++)
                hasFrame |= info.code[i].operation == 3 && info.code[i].offset <= reached;
            if (hasFrame) result.frame = context.reg[info.frameRegister] - info.frameOffset * 16;
        }
        for (int i = 0; i < info.codes;) {
            const auto code = info.code[i];
            const void* operand = &info.code[i + 1];
            const bool done = code.offset <= reached;
            auto near = [&](uint32_t scale) { return read<uint16_t>(operand) * scale; };
            auto far = [&] { return read<uint32_t>(operand); };
            uint64_t& rsp = context.reg[RSP];
            switch (code.operation) {
            case 0: // Push.
                if (done) context.reg[code.info] = read<uint64_t>(nullptr, rsp), rsp += 8;
                i += 1;
                break;
            case 1: // Large allocation.
                if (done) rsp += code.info ? far() : near(8);
                i += code.info ? 3 : 2;
                break;
            case 2: // Small allocation.
                if (done) rsp += code.info * 8 + 8;
                i += 1;
                break;
            case 3: // Frame register.
                if (done) rsp = result.frame;
                i += 1;
                break;
            case 4: // Register saved.
                if (done) context.reg[code.info] = read<uint64_t>(nullptr, result.frame + near(8));
                i += 2;
                break;
            case 5:
                if (done) context.reg[code.info] = read<uint64_t>(nullptr, result.frame + far());
                i += 3;
                break;
            case 6: // Epilog positions, of no use here.
                i += 2;
                break;
            case 7:
                i += 3;
                break;
            case 8: // XMM register saved.
                if (done) context.xmm[code.info] = read<Context::Xmm>(nullptr, result.frame + near(16));
                i += 2;
                break;
            case 9:
                if (done) context.xmm[code.info] = read<Context::Xmm>(nullptr, result.frame + far());
                i += 3;
                break;
            case 10: { // The processor's own frame, below an interrupted instruction.
                if (done) {
                    const uint64_t frame = rsp + code.info * 8;
                    context.rip = read<uint64_t>(nullptr, frame);
                    rsp = read<uint64_t>(nullptr, frame + 24);
                    return result;
                }
                i += 1;
                break;
            }
            default: terminate("Unwind information of an unknown kind");
            }
        }
        if (info.flags & UnwindInfo::chained) {
            function = parentEntry(base, function);
            continue;
        }
        if (info.flags & UnwindInfo::hasHandler && !inProlog) {
            const auto* tail = static_cast<const uint32_t*>(info.tail());
            result.handler = base + tail[0];
            result.data = tail + 1;
        }
        context.rip = read<uint64_t>(nullptr, context.reg[RSP]);
        context.reg[RSP] += 8;
        return result;
    }
}

// Goes from a throw to its callers, one frame of a DLL at a time.
struct Walk {
    Context context; // Of the current frame.
    Context caller{};
    uint32_t scope = 0;
    const Image* image = nullptr;
    const RuntimeFunction* function = nullptr;
    Unwound frame{};

    explicit Walk(const Context& start) : context(start) { find(); }
    void next() {
        // The stack only shrinks on the way out. Anything else is damage, and would never end.
        if (caller.reg[RSP] <= context.reg[RSP]) escape("Damaged stack during an exception");
        context = caller;
        scope = 0;
        find();
    }
    Dispatch dispatch(uint64_t targetPc) const {
        return {context.rip, image->base, function, frame.frame, targetPc, &context, frame.handler, frame.data, nullptr, scope, 0};
    }
    bool sealed = false; // The walk ended at a call that no exception may leave.

private:
    void find() {
        while (context.rip == bits(sotr_call_return)) {
            const Call& call = *read<const Call*>(nullptr, context.reg[RSP] + 32);
            sealed = call.sealed;
            image = nullptr;
            if (!call.resume) return;
            if (sealed) return;
            scope = call.scope;
            context = *call.resume;
        }
        image = imageAt(context.rip);
        if (!image) return;
        function = findFunction(*image, context.rip);
        caller = context;
        frame = unwindFrame(image->base, function, caller);
    }
};

// How a search ends in a C++ catch block.
struct Catch {
    const void* block;
    uint64_t frame; // Of the function that owns the variables.
    int low;        // The first state of the try block.
    int nexts;
    const void* next[2]; // Where to go on, chosen by the block. Without any it returns the address.
};

// The second phase. Runs every destructor between `start` and the target frame, then goes on there.
// Without a target it returns when it reaches the frame that called into the DLL.
void unwind(const Context& start, uint64_t target, uint64_t targetPc, const Record& reason, uint64_t result) {
    Record record = reason;
    record.flags |= unwinding;
    if (!target) record.flags |= exitUnwind;
    const Exception* current = thread.exceptions;
    Walk walk(start);
    for (;; walk.next()) {
        if (!walk.image) {
            if (!target) return;
            escape("An exception lost its handler");
        }
        // The walk may have jumped over the throw and the catch blocks of older exceptions.
        release(at(nullptr, walk.context.reg[RSP]), current);
        const bool last = target && walk.frame.frame == target;
        if (last) record.flags |= targetUnwind;
        if (walk.frame.handler) {
            Dispatch dispatch = walk.dispatch(targetPc);
            const Call call{&walk.context, walk.scope, false};
            const uint64_t answer = callDll(call, walk.frame.handler, bits(&record), walk.frame.frame, bits(&walk.context), bits(&dispatch));
            if (int(answer) != continueSearch) escape("An exception handler gave an invalid answer");
        }
        if (last) break;
    }
    Context& context = walk.context;
    if (record.code != catchCode) {
        context.reg[RAX] = result;
        context.rip = targetPc;
    } else { // The block can throw as well, so its function keeps its place until the end.
        const Catch& plan = *at<const Catch>(nullptr, record.parameter[0]);
        thread.exceptions->caught = true;
        const Call call{&context, uint32_t(plan.low) + 1, false};
        context.rip = callDll(call, plan.block, plan.frame, plan.frame);
        if (plan.nexts) context.rip = bits(plan.next[plan.nexts == 2 && context.rip == 1]);
    }
    release(at(nullptr, context.reg[RSP]));
    sotr_load_context(&context);
}

void storeOrBad(ExceptionPointers* to, const Record&);

// The first phase. Returns when a handler wants the thread to go on where it was. A handler that takes the
// exception starts the second phase itself and does not come back.
void raise(const Context& context, Record& record) {
    Exception exception{thread.exceptions, &record, false};
    thread.exceptions = &exception;
    for (Walk walk(context);; walk.next()) {
        if (!walk.image) {
            if (walk.sealed) terminate("An exception left a destructor or a copy during another one", &record);
            break;
        }
        if (!walk.frame.handler) continue;
        Dispatch dispatch = walk.dispatch(0);
        const Call call{&context, 0, false};
        const int answer = int(callDll(call, walk.frame.handler, bits(&record), walk.frame.frame, bits(&context), bits(&dispatch)));
        if (answer == continueExecution) {
            if (record.flags & noncontinuable) terminate("A handler tried to continue", &record);
            thread.exceptions = exception.previous;
            return;
        }
        if (answer != continueSearch) escape("An exception handler gave an invalid answer");
    }
    // Nobody wants it. The DLL still gets to unlock and free what its frames hold.
    if (Guard* guard = thread.guard; guard && guard->keep) {
        storeOrBad(guard->keep, record);
        unwind(context, 0, 0, record, 0);
        leave(guard);
    }
    char what[256], text[320];
    describe(record, what);
    std::snprintf(text, sizeof(text), "Unhandled %s", what);
    unwind(context, 0, 0, record, 0);
    escape(text);
}

// The newest exception whose catch block runs: what `throw;` and std::current_exception mean.
Exception* currentException() {
    Exception* e = thread.exceptions;
    while (e && !e->caught) e = e->previous;
    return e;
}

struct TryBlock {
    int low, high, catchHigh; // Inclusive: the states of the block, and above `high` those of its catch blocks.
    uint32_t handlers, count;
};
struct Handler {
    uint32_t adjectives, type;
    int32_t object;
    uint32_t block;
    uint32_t parentFrame; // Format 3 only.
    int nexts;
    uint32_t next[2];
};
enum : uint32_t { catchConst = 1, catchVolatile = 2, catchUnaligned = 4, catchReference = 8 };

// The exception tables of one C++ function, in the format of __CxxFrameHandler3 or the compressed 4.
struct CxxTables {
    const uint8_t* base;
    uint32_t start = 0;                               // Of the function or of its catch block.
    uint64_t frame;                                   // Of the function that owns the variables, also in a catch block.
    int state = -1;                                   // What is alive, as an index into the unwind table.
    int floor = -1;                                   // Where the states of this function or catch block end.
    int inside = -1, insideEnd = 0x7fffffff;          // In a catch block: the states its own try blocks can have.
    bool synchronous = false, noexceptional = false;  // Only C++ exceptions count as such; none may leave.

    CxxTables(const Dispatch& dispatch) : base(dispatch.base), frame(dispatch.frame) {
        const RuntimeFunction* function = dispatch.function;
        while (const RuntimeFunction* parent = parentEntry(base, function)) function = parent;
        start = function->begin;
    }
};

struct Tables3 : CxxTables {
    struct Info {
        uint32_t magic, states, unwindMap, tryCount, tryMap, ipCount, ipMap, unwindHelp, throwSpec, flags;
    };
    const Info& info;

    explicit Tables3(const Dispatch& dispatch) : CxxTables(dispatch), info(*at<const Info>(base, dispatch.data[0])) {
        const bool hasFlags = (info.magic & 0x1fffffff) >= cxxMagic + 2;
        synchronous = hasFlags && info.flags & 1;
        noexceptional = hasFlags && info.flags & 4;
        if (dispatch.scope) {
            state = int(dispatch.scope) - 1;
        } else {
            struct Entry {
                uint32_t ip;
                int state;
            };
            const std::span map(at<const Entry>(base, info.ipMap), info.ipCount);
            const uint32_t pc = uint32_t(dispatch.pc - bits(base));
            auto next = std::upper_bound(map.begin(), map.end(), pc, [](uint32_t value, const Entry& e) { return value < e.ip; });
            if (next != map.begin()) state = std::prev(next)->state;
        }
        // Catch blocks share the tables of their function and keep its frame's address in their own frame.
        eachTry([&](const TryBlock& block) {
            return state > block.high && state <= block.catchHigh && eachHandler(block, [&](const Handler& handler) {
                if (handler.block != start) return false;
                frame = read<uint64_t>(nullptr, dispatch.frame + handler.parentFrame);
                floor = inside = block.high;
                insideEnd = block.catchHigh;
                return true;
            });
        });
    }
    template <class F>
    bool eachTry(F&& f) const {
        const auto* map = at<const int32_t>(base, info.tryMap);
        for (uint32_t i = 0; i < info.tryCount; i++, map += 5)
            if (f(TryBlock{map[0], map[1], map[2], uint32_t(map[4]), uint32_t(map[3])})) return true;
        return false;
    }
    template <class F>
    bool eachHandler(const TryBlock& block, F&& f) const {
        const auto* map = at<const uint32_t>(base, block.handlers);
        for (uint32_t i = 0; i < block.count; i++, map += 5)
            if (f(Handler{map[0], map[1], int32_t(map[2]), map[3], map[4], 0, {}})) return true;
        return false;
    }
    template <class F>
    void unwindTo(int target, F&& run) const {
        struct Entry {
            int next;
            uint32_t action;
        };
        const auto* map = at<const Entry>(base, info.unwindMap);
        for (int s = state; s > std::max(target, floor); s = map[s].next)
            if (map[s].action) run(base + map[s].action, frame);
    }
};

struct Tables4 : CxxTables {
    // Reads the compressed form. A number has 7 bits per byte, and as many low 1 bits as bytes follow the first.
    struct Reader {
        const uint8_t* p;
        uint32_t number() {
            const int extra = std::countr_one(uint8_t(*p & 15));
            uint32_t value = 0;
            if (extra == 4)
                value = read<uint32_t>(p, 1);
            else {
                std::memcpy(&value, p, extra + 1);
                value >>= extra + 1;
            }
            p += extra + 1;
            return value;
        }
        uint32_t offset() {
            p += 4;
            return read<uint32_t>(p - 4);
        }
    };
    uint32_t unwindMap = 0, tryMap = 0;

    explicit Tables4(const Dispatch& dispatch) : CxxTables(dispatch) {
        enum { catchBlock = 1, separated = 2, optimizer = 4, hasUnwind = 8, hasTry = 16, onlyCxx = 32, isNoexcept = 64 };
        Reader info{base + dispatch.data[0]};
        const uint8_t header = *info.p++;
        if (header & optimizer) info.number();
        if (header & hasUnwind) unwindMap = info.offset();
        if (header & hasTry) tryMap = info.offset();
        uint32_t ipMap = info.offset(), ipStart = start;
        // A catch block has tables of its own, with its own states, and keeps its function's frame like format 3.
        if (header & catchBlock) frame = read<uint64_t>(nullptr, dispatch.frame + info.number());
        synchronous = header & onlyCxx;
        noexceptional = header & isNoexcept;
        if (dispatch.scope) {
            state = int(dispatch.scope) - 1;
            return;
        }
        if (header & separated) {
            const uint32_t segments = ipMap;
            ipMap = 0;
            for (const RuntimeFunction* part = dispatch.function; part && !ipMap; part = parentEntry(base, part)) {
                Reader list{base + segments};
                for (uint32_t i = list.number(); i && !ipMap; i--) {
                    ipStart = list.offset();
                    const uint32_t map = list.offset();
                    if (ipStart == part->begin) ipMap = map;
                }
            }
            if (!ipMap) return; // A part without states.
        }
        Reader map{base + ipMap};
        uint64_t ip = bits(base) + ipStart;
        for (uint32_t i = map.number(); i; i--) {
            ip += map.number();
            if (dispatch.pc < ip) break;
            state = int(map.number()) - 1;
        }
    }
    template <class F>
    bool eachTry(F&& f) const {
        if (!tryMap) return false;
        Reader map{base + tryMap};
        for (uint32_t i = map.number(); i; i--) {
            TryBlock block{};
            block.low = int(map.number());
            block.high = int(map.number());
            block.catchHigh = int(map.number());
            block.handlers = map.offset();
            if (f(block)) return true;
        }
        return false;
    }
    template <class F>
    bool eachHandler(const TryBlock& block, F&& f) const {
        enum { hasAdjectives = 1, hasType = 2, hasObject = 4, nextIsOffset = 8 };
        Reader map{base + block.handlers};
        for (uint32_t i = map.number(); i; i--) {
            Handler handler{};
            const uint8_t header = *map.p++;
            if (header & hasAdjectives) handler.adjectives = map.number();
            if (header & hasType) handler.type = map.offset();
            if (header & hasObject) handler.object = int32_t(map.number());
            handler.block = map.offset();
            handler.nexts = std::min(header >> 4 & 3, 2);
            for (int n = 0; n < handler.nexts; n++) handler.next[n] = header & nextIsOffset ? map.offset() : start + map.number();
            if (f(handler)) return true;
        }
        return false;
    }
    template <class F>
    void unwindTo(int target, F&& run) const {
        if (!unwindMap || state < 0) return;
        enum { nothing, object, pointer, function };
        Reader map{base + unwindMap};
        const int count = int(map.number());
        const uint8_t* const first = map.p;
        const uint8_t *from = nullptr, *stop = nullptr;
        // Entries link by distance: find the two states first.
        for (int i = 0; i < count && i <= state; i++) {
            if (i == target) stop = map.p;
            if (i == state) from = map.p;
            const uint32_t kind = map.number() & 3;
            if (kind) map.offset();
            if (kind == object || kind == pointer) map.number();
        }
        while (from && from >= first && from > stop) {
            map.p = from;
            const uint32_t link = map.number(), kind = link & 3;
            const uint32_t action = kind ? map.offset() : 0;
            if (kind == function) run(base + action, frame);
            if (kind == object) run(base + action, frame + map.number());
            if (kind == pointer) run(base + action, read<uint64_t>(nullptr, frame + map.number()));
            if (!(link >> 2)) break;
            from -= link >> 2;
        }
    }
};

const Catchable* matchHandler(const uint8_t* base, const Handler& handler, const Record& record) {
    const uint32_t attributes = at<const ThrowInfo>(nullptr, record.parameter[2])->attributes;
    return findCatchable(record, [&](const Catchable& type) {
        const char *wanted = at<const char>(base, handler.type + 16), *thrown = typeName(record, type);
        return (wanted == thrown || !std::strcmp(wanted, thrown)) &&
               !(type.properties & byReferenceOnly && !(handler.adjectives & catchReference)) &&
               !(attributes & (catchConst | catchVolatile | catchUnaligned) & ~handler.adjectives);
    });
}
// Copies an exception object, or the part of it that a handler asks for.
void copyObject(const Call& call, const Record& record, const Catchable& type, void* to) {
    void* from = record.object();
    if (type.properties & simpleType) {
        std::memmove(to, from, type.size);
        if (type.size != 8) return;
        if (void* pointer = read<void*>(to)) { // Pointers convert to pointers to a base class.
            pointer = adjust(pointer, type.member, type.base, type.inBase);
            std::memcpy(to, &pointer, sizeof(pointer));
        }
        return;
    }
    from = adjust(from, type.member, type.base, type.inBase);
    if (!type.copy)
        std::memmove(to, from, type.size);
    else // The third argument: whether to construct virtual bases as well.
        callDll(call, at(nullptr, record.parameter[3] + type.copy), bits(to), bits(from), 1);
}

template <class Tables>
int cxxHandler(Record& record, const Context& thrown, const Dispatch& dispatch) {
    const Tables tables(dispatch);
    if (record.flags & (unwinding | exitUnwind)) {
        int target = -1;
        if (record.flags & targetUnwind) {
            if (record.code != catchCode) return continueSearch;
            target = at<const Catch>(nullptr, record.parameter[0])->low;
        }
        const Call call{dispatch.context, 0, true};
        // Functions of the compiler take the frame second, plain destructors their object first.
        tables.unwindTo(target, [&](const void* action, uint64_t argument) { callDll(call, action, argument, argument); });
        return continueSearch;
    }
    const bool cxx = record.cxx();
    tables.eachTry([&](const TryBlock& block) {
        // With a scope, the state is that of a try block whose catch block threw: that one is over.
        if (block.low + int(dispatch.scope != 0) > tables.state || tables.state > block.high) return false;
        if (block.low <= tables.inside || block.catchHigh > tables.insideEnd) return false;
        return tables.eachHandler(block, [&](const Handler& handler) {
            const bool any = !handler.type || !*at<const char>(tables.base, handler.type + 16);
            const Catchable* type = nullptr;
            if (any ? !cxx && tables.synchronous : !cxx || !(type = matchHandler(tables.base, handler, record))) return false;
            if (type && handler.object) {
                void* slot = at(nullptr, tables.frame + uint64_t(int64_t(handler.object)));
                if (handler.adjectives & catchReference)
                    *static_cast<void**>(slot) = adjust(record.object(), type->member, type->base, type->inBase);
                else
                    copyObject(sealed, record, *type, slot);
            }
            const Catch plan{tables.base + handler.block, tables.frame, block.low, handler.nexts,
                             {tables.base + handler.next[0], tables.base + handler.next[1]}};
            Record reason{catchCode, noncontinuable, &record, record.address, 1, {bits(&plan)}};
            unwind(thrown, dispatch.frame, 0, reason, 0);
            return true;
        });
    });
    if (tables.noexceptional) terminate("An exception reached a noexcept function", &record);
    return continueSearch;
}
MSABI int cxxHandler3(Record* record, uint64_t, const Context* thrown, Dispatch* dispatch) {
    return cxxHandler<Tables3>(*record, *thrown, *dispatch);
}
MSABI int cxxHandler4(Record* record, uint64_t, const Context* thrown, Dispatch* dispatch) {
    return cxxHandler<Tables4>(*record, *thrown, *dispatch);
}
static_assert(std::is_same_v<decltype(&cxxHandler4), LanguageHandler>);

// __try, __except and __finally.
MSABI int seHandler(Record* record, uint64_t frame, const Context* thrown, Dispatch* dispatch) {
    struct Scope {
        uint32_t begin, end, filter, target; // Without a target it is a __finally block.
        bool holds(uint32_t pc) const { return begin <= pc && pc < end; }
    };
    const std::span scopes(reinterpret_cast<const Scope*>(dispatch->data + 1), dispatch->data[0]);
    const uint32_t pc = uint32_t(dispatch->pc - bits(dispatch->base));
    const uint32_t targetPc = uint32_t(dispatch->targetPc - bits(dispatch->base));
    for (uint32_t i = dispatch->scope; i < scopes.size(); i++) {
        const Scope& scope = scopes[i];
        if (!scope.holds(pc)) continue;
        if (record->flags & (unwinding | exitUnwind)) {
            // The __except block of this function that takes over ends the unwind, and so does any scope around it.
            if (record->flags & targetUnwind && (scope.target ? scope.target == targetPc : scope.holds(targetPc))) break;
            if (scope.target) continue;
            const Call call{dispatch->context, i + 1, false};
            callDll(call, dispatch->base + scope.filter, 1, frame);
        } else if (scope.target) {
            int answer = 1; // EXCEPTION_EXECUTE_HANDLER
            if (scope.filter != 1) {
                struct {
                    Record* record;
                    const Context* context;
                } pointers{record, thrown};
                const Call call{thrown, 0, false};
                answer = int(callDll(call, dispatch->base + scope.filter, bits(&pointers), frame));
            }
            if (answer < 0) return continueExecution;
            if (answer > 0) unwind(*thrown, frame, bits(dispatch->base) + scope.target, *record, record->code);
        }
    }
    return continueSearch;
}

} // namespace
struct Stored {
    std::atomic<int> references;
    Record record;
    alignas(16) uint8_t object[];
};
namespace {
const Catchable* wholeType(const Record& record) {
    return findCatchable(record, [](const Catchable&) { return true; });
}
MSABI void pointerCreate(ExceptionPointers* to) {
    *to = {};
}
MSABI void pointerDestroy(ExceptionPointers* p) {
    auto* stored = p->stored;
    if (!stored || --stored->references) return;
    const Record& record = stored->record;
    if (record.cxx())
        if (const uint32_t destroy = at<const ThrowInfo>(nullptr, record.parameter[2])->destroy)
            callDll(sealed, at(nullptr, record.parameter[3] + destroy), record.parameter[1]);
    std::free(stored);
}
MSABI void pointerCopy(ExceptionPointers* to, const ExceptionPointers* from) {
    if (from->stored) ++from->stored->references;
    *to = *from;
}
MSABI void pointerAssign(ExceptionPointers* to, const ExceptionPointers* from) {
    ExceptionPointers old = *to;
    pointerCopy(to, from);
    pointerDestroy(&old);
}
MSABI void pointerSwap(ExceptionPointers* a, ExceptionPointers* b) {
    std::swap(*a, *b);
}
MSABI bool pointerCompare(const ExceptionPointers* a, const ExceptionPointers* b) {
    return a->stored == b->stored;
}
MSABI bool pointerValid(const ExceptionPointers* p) {
    return p->stored;
}

Record cxxRecord(void* object, const void* throwInfo) {
    const Image* image = imageAt(bits(throwInfo));
    return {cxxCode, noncontinuable, nullptr, 0, 4, {cxxMagic, bits(object), bits(throwInfo), bits(image ? image->base : static_cast<const void*>(__ehdr_start))}};
}
// The copy constructor belongs to the DLL and can throw as well.
bool copyWhole(const Record& record, void* to) {
    struct Job {
        const Record& record;
        void* to;
    } job{record, to};
    return guarded([](void* p) {
        const Job& job = *static_cast<Job*>(p);
        // A pointer stays what it was, so the whole object needs no conversion.
        copyObject(Call{}, job.record, *wholeType(job.record), job.to);
    }, &job);
}
bool store(ExceptionPointers& to, const Record& record) {
    const uint32_t size = record.cxx() ? wholeType(record)->size : 0;
    auto* stored = static_cast<Stored*>(std::malloc(sizeof(Stored) + size));
    if (!stored) return false;
    new (stored) Stored{1, record};
    if (record.cxx()) {
        if (!copyWhole(record, stored->object)) {
            std::free(stored);
            return false;
        }
        stored->record.parameter[1] = bits(stored->object);
    }
    to = {stored, nullptr};
    return true;
}

} // namespace
void copyText(const StdException& from, StdException& to);
// A copy made for a handler of a base class becomes that base class.
template <StdClass& Class>
MSABI void* copyStd(StdException* to, const StdException* from) {
    std::memcpy(to + 1, from + 1, Class.catchable.size - sizeof(StdException));
    copyText(*from, *to);
    to->vtable = Class.vtable();
    return to;
}
// In one file, so that parents are ready before their children.
extern StdClass exceptionClass, badException, badCast, logicError, runtimeError, systemErrorBase;
#define SOTR_CLASS(variable, name, parent, ...) \
    StdClass variable(".?AV" name "@std@@", parent, reinterpret_cast<void*>(copyStd<variable>) __VA_OPT__(, sizeof(__VA_ARGS__)))
SOTR_CLASS(exceptionClass, "exception", nullptr);
SOTR_CLASS(badException, "bad_exception", &exceptionClass);
SOTR_CLASS(badCast, "bad_cast", &exceptionClass);
SOTR_CLASS(badAlloc, "bad_alloc", &exceptionClass);
SOTR_CLASS(badFunctionCall, "bad_function_call", &exceptionClass);
SOTR_CLASS(logicError, "logic_error", &exceptionClass);
SOTR_CLASS(lengthError, "length_error", &logicError);
SOTR_CLASS(outOfRange, "out_of_range", &logicError);
SOTR_CLASS(invalidArgument, "invalid_argument", &logicError);
SOTR_CLASS(futureError, "future_error", &logicError, StdError);
SOTR_CLASS(runtimeError, "runtime_error", &exceptionClass);
SOTR_CLASS(regexError, "regex_error", &runtimeError, StdError);
SOTR_CLASS(systemErrorBase, "_System_error", &runtimeError, StdError);
SOTR_CLASS(systemError, "system_error", &systemErrorBase, StdError);
SOTR_CLASS(iosFailure, "failure@ios_base", &systemError, StdError);
#undef SOTR_CLASS
namespace {

void storeOrBad(ExceptionPointers* to, const Record& record) {
    *to = {};
    if (store(*to, record)) return;
    StdException bad{badException.vtable(), "bad exception", false};
    store(*to, cxxRecord(&bad, &badException.thrown));
}
MSABI void pointerCurrent(ExceptionPointers* to) {
    if (const Exception* current = currentException())
        storeOrBad(to, *current->record);
    else
        *to = {};
}
MSABI void pointerFrom(ExceptionPointers* to, void* object, const void* throwInfo) {
    storeOrBad(to, cxxRecord(object, throwInfo));
}

MSABI const Record** currentRecord() {
    static thread_local const Record* record;
    const Exception* current = currentException();
    record = current ? current->record : nullptr;
    return &record;
}
MSABI const Context** currentContext() {
    static thread_local const Context* context; // Nobody asks for it, except to print a crash.
    return &context;
}

struct ExceptionText { // __std_exception_data
    const char* text;
    bool owned;
};
MSABI void exceptionCopy(const ExceptionText* from, ExceptionText* to) {
    char* copy = from->owned && from->text ? strdup(from->text) : nullptr;
    *to = {copy ? copy : from->owned ? nullptr : from->text, copy != nullptr};
}
MSABI void exceptionDestroy(ExceptionText* data) {
    if (data->owned) std::free(const_cast<char*>(data->text));
    *data = {};
}
MSABI void* stdDestroy(StdException* self, uint32_t mode) {
    exceptionDestroy(reinterpret_cast<ExceptionText*>(&self->text));
    if (mode & 1) std::free(self);
    return self;
}
MSABI const char* stdWhat(const StdException* self) {
    return self->text ? self->text : "Unknown exception";
}

struct TypeInfo { // __std_type_info_data
    void* undecorated;
    char name[1]; // Starts with a dot that says nothing.
};
MSABI int typeCompare(const TypeInfo* a, const TypeInfo* b) {
    return a == b ? 0 : std::strcmp(a->name + 1, b->name + 1);
}

// Microsoft's run-time type information.
struct Locator {
    uint32_t signature, offset, constructor, type, hierarchy, self;
};
struct Hierarchy {
    uint32_t signature, attributes, count, bases;
};
struct BaseClass {
    uint32_t type, contained; // The classes below this one follow it in the list.
    int32_t member, base, inBase;
    uint32_t attributes, hierarchy;
};
enum : uint32_t { notVisible = 1, ambiguous = 2 };

// Null when the object has no such base class, or more than one. `object` is where its virtual table pointer is.
MSABI void* castObject(void* object, int32_t tableOffset, const char* sourceType, const char* targetType) {
    if (!object) return nullptr;
    const Locator* const described = read<const Locator* const*>(object)[-1];
    if (!described) return nullptr; // An object of the stand-ins.
    const Locator& locator = *described;
    const uint8_t* base = at<const uint8_t>(&locator, -uint64_t(locator.self));
    uint8_t* whole = static_cast<uint8_t*>(object) - locator.offset;
    if (locator.constructor) whole -= read<int32_t>(object, -int64_t(locator.constructor));
    const uint8_t* source = static_cast<uint8_t*>(object) - tableOffset;
    const auto& hierarchy = *at<const Hierarchy>(base, locator.hierarchy);
    const auto* list = at<const uint32_t>(base, hierarchy.bases);
    auto entry = [&](uint32_t i) -> const BaseClass& { return *at<const BaseClass>(base, list[i]); };
    auto is = [&](const BaseClass& c, const char* type) {
        const char* name = at<const char>(base, c.type);
        return name == type || !std::strcmp(name + 16, type + 16);
    };
    auto place = [&](const BaseClass& c) { return static_cast<uint8_t*>(adjust(whole, c.member, c.base, c.inBase)); };
    void *down = nullptr, *across = nullptr;
    bool manyDown = false, manyAcross = false, sourceVisible = false;
    for (uint32_t i = 0; i < hierarchy.count; i++) {
        const BaseClass& c = entry(i);
        if (is(c, sourceType) && place(c) == source && !(c.attributes & notVisible)) sourceVisible = true;
        if (!is(c, targetType)) continue;
        void* candidate = place(c);
        if (!(c.attributes & notVisible)) {
            manyAcross |= c.attributes & ambiguous || (across && across != candidate);
            across = candidate;
        }
        // From a base class to a class around it, if the way between them is public: that class' own list tells.
        const auto* own = at<const uint32_t>(base, at<const Hierarchy>(base, c.hierarchy)->bases);
        for (uint32_t n = 0; n <= c.contained; n++) {
            const BaseClass& inner = entry(i + n);
            if (!is(inner, sourceType) || place(inner) != source) continue;
            if (at<const BaseClass>(base, own[n])->attributes & notVisible) continue;
            manyDown |= down && down != candidate;
            down = candidate;
        }
    }
    if (down) return manyDown ? nullptr : down;
    return sourceVisible && !manyAcross ? across : nullptr;
}

[[noreturn]] MSABI void stdTerminate() {
    const Exception* e = thread.exceptions;
    terminate("std::terminate was called", e ? e->record : nullptr);
}
[[noreturn]] MSABI void pureCall() {
    escape("A pure virtual function was called");
}
MSABI void nothingToFree(void*) {} // The list of names that type_info::name() made. No DLL asks for names.
MSABI const RuntimeFunction* lookupFunction(uint64_t pc, uint64_t* base, void*) {
    const Image* image = imageAt(pc);
    if (!image) return nullptr;
    *base = bits(image->base);
    return findFunction(*image, pc);
}
// The last argument asks where registers were saved. The C runtime passes null, and we leave it alone.
MSABI const void* virtualUnwind(uint32_t type, const uint8_t* base, uint64_t pc, const RuntimeFunction* function,
                                Context* context, const void** data, uint64_t* frame, void*) {
    context->rip = pc;
    const Unwound result = unwindFrame(base, function, *context);
    *frame = result.frame;
    if (!type || !result.handler) return nullptr;
    *data = result.data;
    return result.handler;
}
} // namespace

SOTR_WITH_CONTEXT(sotr_capture_context, sotrCaptureContext);
SOTR_WITH_CONTEXT(sotr_raise_exception, sotrRaiseException);
SOTR_WITH_CONTEXT(sotr_throw, sotrThrow);
SOTR_WITH_CONTEXT(sotr_unwind, sotrUnwind);
SOTR_WITH_CONTEXT(sotr_rethrow_pointer, sotrRethrowPointer);
SOTR_WITH_CONTEXT(sotr_bad_cast, sotrBadCast);

void sotrCaptureContext(Context* context) {
    *at<Context>(nullptr, context->reg[RCX]) = *context;
}
void sotrRaiseException(Context* context) {
    const auto* parameters = at<const uint64_t>(nullptr, context->reg[R9]);
    Record record{uint32_t(context->reg[RCX]), uint32_t(context->reg[RDX]) & noncontinuable, nullptr, context->rip, 0, {}};
    if (parameters) record.count = std::min<uint32_t>(uint32_t(context->reg[R8]), std::size(record.parameter));
    std::copy_n(parameters, record.count, record.parameter);
    raise(*context, record);
}
void sotrThrow(Context* context) {
    if (!context->reg[RDX]) throwAgain(context);
    throwCxx(context, at(nullptr, context->reg[RCX]), at(nullptr, context->reg[RDX]));
}
void sotrUnwind(Context* context) { // RtlUnwindEx(frame, target, record, result, context, history)
    Record none{0xC0000027, 0, nullptr, context->rip, 0, {}}; // STATUS_UNWIND
    const auto* record = at<const Record>(nullptr, context->reg[R8]);
    unwind(*context, context->reg[RCX], context->reg[RDX], record ? *record : none, context->reg[R9]);
}
void sotrRethrowPointer(Context* context) {
    ExceptionPointers copy;
    pointerCopy(&copy, at<const ExceptionPointers>(nullptr, context->reg[RCX]));
    rethrow(context, copy);
}
void sotrBadCast(Context* context) {
    throwStd(context, badCast, "Bad dynamic_cast!");
}

// __RTDynamicCast: only a failed cast of a reference throws, so only that saves the registers.
extern "C" {
[[gnu::visibility("hidden"), gnu::used]] MSABI void* sotrCast(void* object, int32_t tableOffset, const char* source, const char* target) {
    return castObject(object, tableOffset, source, target);
}
[[gnu::visibility("hidden")]] void sotr_dynamic_cast();
}
asm(R"(.pushsection .text
.hidden sotr_dynamic_cast
.globl sotr_dynamic_cast
.type sotr_dynamic_cast,@function
sotr_dynamic_cast:
    sub $0x28,%rsp
    call sotrCast
    add $0x28,%rsp
    test %rax,%rax
    jnz 1f
    cmpl $0,0x28(%rsp)
    jne sotr_bad_cast
1:  ret
.size sotr_dynamic_cast,.-sotr_dynamic_cast
.popsection)");

StdClass::StdClass(const char* name, const StdClass* parent, void* copy, uint32_t size) : parent(parent) {
    auto offset = [](const void* p) { return uint32_t(bits(p) - bits(__ehdr_start)); };
    static_assert(sizeof(StdError) == 40);
    std::strncpy(type.name, name, sizeof(type.name) - 1);
    catchable = {0, offset(&type), 0, -1, 0, size, offset(copy)};
    for (const StdClass* c = this; c; c = c->parent) {
        catchables.entries[catchables.count] = offset(&c->catchable);
        bases[catchables.count++] = offset(&c->base);
    }
    base = {offset(&type), uint32_t(catchables.count - 1), 0, -1, 0, 0x40, offset(&hierarchy)};
    hierarchy = {0, 0, uint32_t(catchables.count), offset(bases)};
    locator = {1, 0, 0, offset(&type), offset(&hierarchy), offset(&locator)};
    table[0] = &locator;
    table[1] = reinterpret_cast<void*>(stdDestroy);
    table[2] = reinterpret_cast<void*>(stdWhat);
    thrown = {0, offset(reinterpret_cast<void*>(stdDestroy)), 0, offset(&catchables)};
}
void copyText(const StdException& from, StdException& to) {
    exceptionCopy(reinterpret_cast<const ExceptionText*>(&from.text), reinterpret_cast<ExceptionText*>(&to.text));
}

void throwCxx(const Context* caller, void* object, const void* throwInfo) {
    Record record = cxxRecord(object, throwInfo);
    record.address = caller->rip;
    raise(*caller, record);
    __builtin_unreachable(); // Not continuable.
}
void throwStd(const Context* caller, const StdClass& type, const char* text, int32_t value, const void* category) {
    text = text ? strdup(text) : nullptr;
    StdError object{{type.vtable(), text, text != nullptr}, value, category};
    throwCxx(caller, &object, &type.thrown);
}
void throwAgain(const Context* caller) {
    const Exception* current = currentException();
    if (!current) escape("throw; without an exception");
    Record record = *current->record;
    record.flags |= noncontinuable;
    record.address = caller->rip;
    raise(*caller, record);
    __builtin_unreachable();
}
void rethrow(const Context* caller, ExceptionPointers& taken) {
    if (!taken.stored) throwStd(caller, badException, "bad exception");
    Record record = taken.stored->record;
    record.flags |= noncontinuable;
    record.address = caller->rip;
    bool whole = true;
    if (record.cxx()) { // Each rethrow has its own object, which may outlive the pointer.
        void* copy = alloca(wholeType(record)->size + 16);
        copy = at(nullptr, (bits(copy) + 15) & ~15ull);
        whole = copyWhole(record, copy);
        record.parameter[1] = bits(copy);
    }
    forget(taken);
    if (!whole) throwStd(caller, badException, "bad exception");
    raise(*caller, record);
    __builtin_unreachable();
}
void forget(ExceptionPointers& pointer) {
    pointerDestroy(&pointer);
    pointer = {};
}
bool uncaughtException() {
    for (const Exception* e = thread.exceptions; e; e = e->previous)
        if (!e->caught && e->record->cxx()) return true;
    return false;
}

static bool runGuarded(void (*body)(void*), void* context, ExceptionPointers* keep) {
    Guard guard;
    guard.previous = thread.guard;
    guard.keep = keep;
    if (_setjmp(guard.jump)) {
        thread.guard = guard.previous;
        return false;
    }
    thread.guard = &guard;
    body(context);
    thread.guard = guard.previous;
    return true;
}
bool guarded(void (*body)(void*), void* context) {
    FloatState floats;
    enterThread();
    return runGuarded(body, context, nullptr);
}
bool attempt(void (*body)(void*), void* context, ExceptionPointers& caught) {
    return runGuarded(body, context, &caught);
}
void escape(const char* reason) {
    std::fprintf(stderr, "[SOTR] XeSS: %s\n", reason);
    Guard* guard = thread.guard;
    while (guard && guard->keep) guard = guard->previous;
    leave(guard);
}

std::span<const Export> exceptionExports() {
#define SOTR_EXPORT(name, function) {name, reinterpret_cast<void*>(function)}
    static const Export table[]{
        SOTR_EXPORT("RaiseException", sotr_raise_exception),
        SOTR_EXPORT("RtlCaptureContext", sotr_capture_context),
        SOTR_EXPORT("RtlLookupFunctionEntry", lookupFunction),
        SOTR_EXPORT("RtlVirtualUnwind", virtualUnwind),
        SOTR_EXPORT("RtlUnwindEx", sotr_unwind),
        SOTR_EXPORT("__C_specific_handler", seHandler),
        SOTR_EXPORT("__CxxFrameHandler3", cxxHandler3),
        SOTR_EXPORT("__CxxFrameHandler4", cxxHandler4),
        SOTR_EXPORT("_CxxThrowException", sotr_throw),
        SOTR_EXPORT("__RTDynamicCast", sotr_dynamic_cast),
        SOTR_EXPORT("__current_exception", currentRecord),
        SOTR_EXPORT("__current_exception_context", currentContext),
        SOTR_EXPORT("__std_terminate", stdTerminate),
        SOTR_EXPORT("__std_exception_copy", exceptionCopy),
        SOTR_EXPORT("__std_exception_destroy", exceptionDestroy),
        SOTR_EXPORT("__std_type_info_compare", typeCompare),
        SOTR_EXPORT("__std_type_info_destroy_list", nothingToFree),
        SOTR_EXPORT("_purecall", pureCall),
        SOTR_EXPORT("?__ExceptionPtrCreate@@YAXPEAX@Z", pointerCreate),
        SOTR_EXPORT("?__ExceptionPtrDestroy@@YAXPEAX@Z", pointerDestroy),
        SOTR_EXPORT("?__ExceptionPtrCopy@@YAXPEAXPEBX@Z", pointerCopy),
        SOTR_EXPORT("?__ExceptionPtrAssign@@YAXPEAXPEBX@Z", pointerAssign),
        SOTR_EXPORT("?__ExceptionPtrSwap@@YAXPEAX0@Z", pointerSwap),
        SOTR_EXPORT("?__ExceptionPtrCompare@@YA_NPEBX0@Z", pointerCompare),
        SOTR_EXPORT("?__ExceptionPtrToBool@@YA_NPEBX@Z", pointerValid),
        SOTR_EXPORT("?__ExceptionPtrCurrentException@@YAXPEAX@Z", pointerCurrent),
        SOTR_EXPORT("?__ExceptionPtrRethrow@@YAXPEBX@Z", sotr_rethrow_pointer),
        SOTR_EXPORT("?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z", pointerFrom),
    };
#undef SOTR_EXPORT
    return table;
}
} // namespace sotr::host
