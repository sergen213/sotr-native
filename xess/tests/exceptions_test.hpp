#pragma once
// Shared by the scenarios, which are compiled for Linux and for Windows, and the code that only a DLL can run.
#ifdef _WIN32
using size_t = decltype(sizeof(0));
#define IMPORT extern "C" __declspec(dllimport)
#define API extern "C" __declspec(dllexport)
// The little of Microsoft's headers that clang and the tests need.
class type_info {
public:
    virtual ~type_info();
    type_info& operator=(const type_info&) = delete;
    bool operator==(const type_info&) const;

private:
    void* undecorated;
    char name[1];
};
struct ExceptionData {
    const char* text;
    bool owned;
};
IMPORT void __std_exception_copy(const ExceptionData*, ExceptionData*);
IMPORT void __std_exception_destroy(ExceptionData*);
namespace std {
using ::type_info;
class exception {
public:
    exception() : data{} {}
    exception(const char* text) {
        ExceptionData from{text, true};
        __std_exception_copy(&from, &data);
    }
    exception(const exception& other) { __std_exception_copy(&other.data, &data); }
    virtual ~exception() { __std_exception_destroy(&data); }
    virtual const char* what() const { return data.text ? data.text : "Unknown exception"; }

private:
    ExceptionData data;
};
class runtime_error : public exception {
public:
    using exception::exception;
};
class bad_cast : public exception {};
class bad_exception : public exception {};
} // namespace std
IMPORT void* testAllocate(size_t);
IMPORT void testFree(void*);
inline void* operator new(size_t, void* p) noexcept { return p; }

IMPORT void _CxxThrowException(void*, void*);
__declspec(dllimport) void __ExceptionPtrCreate(void*);
__declspec(dllimport) void __ExceptionPtrDestroy(void*);
__declspec(dllimport) void __ExceptionPtrCopy(void*, const void*);
__declspec(dllimport) void __ExceptionPtrAssign(void*, const void*);
__declspec(dllimport) bool __ExceptionPtrToBool(const void*);
__declspec(dllimport) void __ExceptionPtrCurrentException(void*);
__declspec(dllimport) void __ExceptionPtrRethrow(const void*);
namespace std {
class exception_ptr {
public:
    exception_ptr() { __ExceptionPtrCreate(this); }
    exception_ptr(const exception_ptr& other) { __ExceptionPtrCopy(this, &other); }
    exception_ptr& operator=(const exception_ptr& other) {
        __ExceptionPtrAssign(this, &other);
        return *this;
    }
    ~exception_ptr() { __ExceptionPtrDestroy(this); }
    explicit operator bool() const { return __ExceptionPtrToBool(this); }

private:
    void* data[2];
};
inline exception_ptr current_exception() {
    exception_ptr p;
    __ExceptionPtrCurrentException(&p);
    return p;
}
[[noreturn]] inline void rethrow_exception(exception_ptr p) {
    __ExceptionPtrRethrow(&p);
    __builtin_unreachable();
}
} // namespace std
#define alloca __builtin_alloca
#else
#include <alloca.h>
#include <exception>
#include <new>
#include <stdexcept>
#include <typeinfo>
#define IMPORT extern "C" __attribute__((ms_abi))
#define API extern "C"
#endif
#define NOINLINE __attribute__((noinline))

IMPORT void testNote(const char*, int); // Writes one step of the trace.
IMPORT void testLive(int change);       // Counts objects that need a destructor.
IMPORT int testUncaught();

struct Local { // Something with a destructor.
    int id;
    explicit Local(int i) : id(i) {
        testLive(1);
        testNote("+", id);
    }
    Local(const Local&) = delete;
    ~Local() {
        testNote("-", id);
        testLive(-1);
    }
};
struct Value { // An exception object. When it is copied is up to the compiler, so that is not in the trace.
    int id;
    explicit Value(int i) : id(i) { testLive(1); }
    Value(const Value& other) : id(other.id) { testLive(1); }
    virtual ~Value() {
        testLive(-1);
        id = -1;
    }
};
