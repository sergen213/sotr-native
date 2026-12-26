#include "exceptions_test.hpp"

// What only a DLL can do: structured exceptions, walking its own stack, and mistakes that end a call.
extern "C" int _fltused = 0;
extern void* const typeInfoTable __asm__("??_7type_info@@6B@"); // Every type descriptor names it, nothing here uses it.
void* const typeInfoTable = nullptr;
extern "C" int __std_type_info_compare(const void*, const void*);
bool type_info::operator==(const type_info& other) const {
    return !__std_type_info_compare(&undecorated, &other.undecorated);
}
void* operator new(size_t size) { return testAllocate(size); }
void operator delete(void* p) noexcept { testFree(p); }
void operator delete(void* p, size_t) noexcept { testFree(p); }

struct Record {
    unsigned code, flags;
    Record* inner;
    void* address;
    unsigned count;
    size_t parameter[15];
};
struct Pointers {
    Record* record;
    void* context;
};
struct alignas(16) Context {
    char bytes[0x4D0];
    size_t& rsp() { return *reinterpret_cast<size_t*>(bytes + 0x98); }
    size_t& rip() { return *reinterpret_cast<size_t*>(bytes + 0xF8); }
};
struct Function {
    unsigned begin, end, unwind;
};
IMPORT void RaiseException(unsigned code, unsigned flags, unsigned count, const size_t* parameters);
IMPORT void RtlCaptureContext(Context*);
IMPORT Function* RtlLookupFunctionEntry(size_t pc, size_t* base, void*);
IMPORT void* RtlVirtualUnwind(unsigned type, size_t base, size_t pc, Function*, Context*, void** data, size_t* frame, void*);
IMPORT void RtlUnwindEx(void* frame, void* target, Record*, void* result, Context*, void*);
IMPORT void _purecall();
IMPORT void** __current_exception();
extern "C" void keepRegisters(void (*body)());
extern "C" int keptRegisters(void (*body)());
extern "C" void clobberRegisters(void (*thrower)());
extern "C" int indexed(int which);
extern "C" int customHandler();
extern "C" char customTarget[];

namespace {
NOINLINE void raise(unsigned code, unsigned flags = 0) {
    Local here{int(code)};
    const size_t parameters[]{11, 22};
    RaiseException(code, flags, 2, parameters);
    testNote("resumed", int(code));
}
NOINLINE int filter(Pointers* pointers, unsigned code, int answer) {
    testNote("filter", int(pointers->record->parameter[1] + pointers->record->count + (pointers->record->code == code)));
    return answer;
}
NOINLINE void throwValue(int i) {
    Local here(i);
    throw Value(i);
}
NOINLINE void finallyAround(int code) {
    __try {
        __try {
            raise(unsigned(code));
        } __finally {
            testNote("first finally", _abnormal_termination());
        }
    } __finally {
        testNote("second finally", _abnormal_termination());
    }
}
NOINLINE void throwInFinally() {
    __try {
        throwValue(1);
    } __finally {
        testNote("replacing", 0);
        throwValue(2);
    }
}
} // namespace

API void structured(int which) {
    switch (which) {
    case 0: // Filters from the inside out, then the blocks between the throw and the handler.
        __try {
            __try {
                finallyAround(0x1234);
            } __except (filter(static_cast<Pointers*>(_exception_info()), 0x1234, 0)) {
                testNote("wrong", 0);
            }
        } __except (filter(static_cast<Pointers*>(_exception_info()), _exception_code(), 1)) {
            testNote("handled", int(_exception_code()));
        }
        break;
    case 1: // The thread goes on after RaiseException.
        __try {
            finallyAround(0x77);
        } __except (filter(static_cast<Pointers*>(_exception_info()), 0x77, -1)) {
            testNote("wrong", 1);
        }
        break;
    case 2: // A C++ exception ends in a structured handler.
        __try {
            throwValue(5);
        } __except (1) {
            testNote("handled", _exception_code() == 0xE06D7363);
        }
        break;
    case 3:
        __try {
            finallyAround(0x55);
        } __except (1) {
            testNote("handled", int(_exception_code()));
        }
        testNote("uncaught", testUncaught());
        break;
    }
}
API void collides() {
    try {
        throwInFinally();
    } catch (Value& v) {
        testNote("second", v.id);
    }
    testNote("uncaught", testUncaught());
}
API void foreignInCxx() { // catch (...) only sees C++ exceptions, but the destructors run.
    __try {
        [] {
            Local a(1);
            try {
                raise(0x99);
            } catch (...) {
                testNote("wrong", 2);
            }
        }();
    } __except (1) {
        testNote("handled", int(_exception_code()));
    }
}
API void escapes(int i) {
    Local a(1);
    try {
        throwValue(i);
    } catch (int) {
        testNote("wrong", 3);
    }
}
API void escapesText() {
    throw std::runtime_error("no such file");
}
API void escapesFromCatch() {
    try {
        throwValue(1);
    } catch (Value& v) {
        Local here(9);
        throwValue(v.id + 1);
    }
}
API void escapesRethrown() {
    try {
        throwValue(1);
    } catch (...) {
        throw;
    }
}
API void leavesNoexcept() {
    []() noexcept { throwValue(4); }();
}
API void throwsNothing() {
    throw;
}
struct Bad {
    ~Bad() noexcept(false) { throwValue(8); }
};
API void leavesDestructor() {
    try {
        Bad bad;
        throwValue(7);
    } catch (...) {
        testNote("wrong", 4);
    }
}
struct Uncopyable {
    int id = 3;
    Uncopyable() { testLive(1); }
    Uncopyable(const Uncopyable&) { throw 5; }
    ~Uncopyable() { testLive(-1); }
};
API void copyFailsInCatch() {
    try {
        throw Uncopyable();
    } catch (Uncopyable u) {
        testNote("wrong", u.id);
    }
}
API void copyFailsInPointer() {
    std::exception_ptr p;
    try {
        throw Uncopyable();
    } catch (...) {
        p = std::current_exception();
    }
    try {
        std::rethrow_exception(p);
    } catch (std::bad_exception& e) {
        testNote("bad", e.what() != nullptr);
    }
}
API void pure() {
    _purecall();
}
API void callsBack(void (*callback)(void*), void* argument) {
    Local here(6);
    try {
        callback(argument);
    } catch (...) {
        testNote("wrong", 5);
    }
}
API void* currentIs(int i) {
    void* before = *__current_exception();
    try {
        throwValue(i);
    } catch (Value& v) {
        Record* record = static_cast<Record*>(*__current_exception());
        return record && record->parameter[1] == reinterpret_cast<size_t>(&v) ? before : &v;
    }
    return nullptr;
}
API NOINLINE int walk(int depth) {
    if (depth) {
        const int below = walk(depth - 1);
        testLive(0); // Keeps the optimizer from making a loop of this.
        return below + 1;
    }
    Context context;
    RtlCaptureContext(&context);
    int frames = 0;
    size_t base = 0, frame = 0;
    void* data = nullptr;
    while (Function* f = RtlLookupFunctionEntry(context.rip(), &base, nullptr)) {
        const size_t before = context.rsp();
        RtlVirtualUnwind(0, base, context.rip(), f, &context, &data, &frame, nullptr);
        if (context.rsp() <= before) return -1;
        frames++;
    }
    return frames * 1000;
}
API int registers() {
    return keptRegisters([] {
        try {
            clobberRegisters([] { throwValue(3); });
        } catch (Value& v) {
            testNote("caught", v.id);
        }
    });
}
extern "C" void noteDestroyed(int* object) { // A destructor for exceptions_frames.S.
    testNote("-", *object);
}
extern "C" void throwFor(int which) {
    if (which == 3) throw 2.5;
    if (which != 9) throw which;
}
API int compact(int which) {
    try {
        return indexed(which);
    } catch (float f) {
        return 1000 + int(f * 2);
    }
}
extern "C" int unwindingHandler(Record* record, void* frame, Context* context, void*) {
    if (record->flags & 6) {
        testNote("target", (record->flags & 0x20) != 0);
        return 1;
    }
    RtlUnwindEx(frame, customTarget, record, reinterpret_cast<void*>(size_t(record->code) + 1), context, nullptr);
    return 1;
}
extern "C" void raiseForCustom() {
    raise(0x41);
}
API int custom() {
    return customHandler();
}
struct Small {
    int i;
};
API int benchmark(int count) {
    int sum = 0;
    for (int i = 0; i < count; i++) {
        try {
            [](int n) NOINLINE { throw Small{n}; }(i);
        } catch (Small& s) {
            sum += s.i & 1;
        }
    }
    return sum;
}
extern "C" void throwFloat() {
    throw 1.5f;
}
