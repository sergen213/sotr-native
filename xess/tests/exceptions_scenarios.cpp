#include "exceptions_test.hpp"

// What a program may do with exceptions. The trace of the native build is the expected one.
namespace {
struct Other {
    int filler = 5;
    virtual ~Other() {}
};
struct Derived : Other, Value { // Value is not at the start.
    explicit Derived(int i) : Value(i) {}
};
struct Left : virtual Value {
    Left() : Value(0) {}
};
struct Right : virtual Value {
    Right() : Value(0) {}
};
struct Diamond : Left, Right {
    int more = 9;
    explicit Diamond(int i) : Value(i) {}
};
struct Private : private Value {
    explicit Private(int i) : Value(i) {}
};
struct Twice : Left, Derived { // Value is there twice: a handler for it must not match.
    explicit Twice(int i) : Value(1), Derived(i) {}
};
struct alignas(16) Large {
    char bytes[1000];
    Large() {
        for (int i = 0; i < 1000; i++) bytes[i] = char(i);
    }
};
enum Color { red, green };

NOINLINE void thrower(int what) {
    Local here(what);
    alignas(Derived) static char room[sizeof(Derived)]; // Pointers to it outlive this function.
    Derived* const kept = new (room) Derived(40);
    testLive(-1);
    switch (what) {
    case 0: throw Value(100);
    case 1: throw Derived(101);
    case 2: throw Diamond(102);
    case 3: throw Private(103);
    case 4: throw Twice(104);
    case 5: throw 105;
    case 6: throw "text";
    case 7: throw kept;
    case 8: throw static_cast<Derived*>(nullptr);
    case 9: throw green;
    case 10: throw 1.5;
    case 11: throw Large();
    case 12: throw static_cast<const Value*>(kept);
    case 13: throw std::runtime_error("wrong");
    case 14: throw red;
    case 15: throw static_cast<unsigned long long>(1) << 40;
    }
    testNote("no throw", what);
}

NOINLINE void byReference(int what) {
    Local around(-1);
    try {
        Local inside(-2);
        thrower(what);
    } catch (const Value& v) {
        testNote("Value&", v.id);
    } catch (const int& i) {
        testNote("int&", i);
    } catch (const char* s) {
        testNote(s, 0);
    } catch (Color c) {
        testNote("Color", c);
    } catch (Value* p) {
        testNote("Value*", p ? p->id : 0);
    } catch (const Value* p) {
        testNote("const Value*", p ? p->id : 0);
    } catch (std::exception& e) {
        testNote(e.what(), 0);
    } catch (const Large& l) {
        testNote("Large&", l.bytes[77]);
    } catch (...) {
        testNote("...", 0);
    }
    testNote("after", what);
}
NOINLINE void byValue(int what) {
    int kept = what * 3;
    double number = what + 0.5;
    try {
        try {
            thrower(what);
        } catch (Derived d) {
            testNote("Derived", d.id + d.filler);
        } catch (Diamond d) {
            testNote("Diamond", d.id + d.more);
        }
    } catch (Value v) {
        testNote("Value", v.id);
    } catch (Large l) {
        Local inCatch(l.bytes[50]);
        testNote("Large", int(reinterpret_cast<size_t>(&l) & 15));
    } catch (unsigned long long u) {
        testNote("wide", int(u >> 30));
    } catch (double d) {
        testNote("double", int(d * 2));
    } catch (std::exception e) {
        testNote("sliced", 0);
    } catch (...) {
        testNote("...", 0);
    }
    testNote("kept", kept + int(number * 2));
}

NOINLINE void again() {
    Local here(1);
    throw;
}
void rethrows() {
    try {
        try {
            try {
                thrower(0);
            } catch (Value& v) {
                Local inCatch(2);
                v.id++;
                again();
            }
        } catch (Value& v) {
            testNote("again", v.id);
            v.id++;
            try {
                throw;
            } catch (Value& inner) {
                testNote("inner", inner.id);
            }
            try {
                thrower(5);
            } catch (int) {
                testNote("other", v.id);
            }
            throw; // The first one, not the int.
        }
    } catch (Value& v) {
        testNote("last", v.id);
    }
}
void replaces() {
    for (int i = 0; i < 3; i++) {
        try {
            Local around(i);
            try {
                thrower(1);
            } catch (Derived& d) {
                Local inCatch(d.id);
                if (i) throw Value(d.id + i);
                testNote("stays", i);
            }
        } catch (Value& v) {
            testNote("replaced", v.id);
            continue;
        }
        testNote("loop", i);
    }
}
void nested() {
    try {
        Local a(1);
        try {
            Local b(2);
            try {
                Local c(3);
                thrower(5);
            } catch (Value&) {
                testNote("wrong", 0);
            }
            testNote("skipped", 0);
        } catch (int i) {
            Local d(4);
            try {
                Local e(5);
                try {
                    thrower(0);
                } catch (Value& v) {
                    Local f(6);
                    try {
                        thrower(10);
                    } catch (int) {
                        testNote("wrong", 1);
                    }
                    testNote("skipped", 1);
                }
            } catch (double) {
                testNote("double", i);
                throw Value(7);
            }
        }
    } catch (const Value& v) {
        testNote("out", v.id);
    }
}

struct Careful { // Uses exceptions of its own while another one passes.
    int id;
    ~Careful() {
        testNote("uncaught", testUncaught());
        try {
            Local a(id);
            thrower(id);
        } catch (int i) {
            testNote("inside", i);
            testNote("uncaught", testUncaught());
        } catch (Value& v) {
            testNote("inside", v.id);
        }
    }
};
void destructorsThatCatch() {
    testNote("uncaught", testUncaught());
    try {
        Careful a{5};
        Careful b{0};
        thrower(13);
    } catch (std::exception& e) {
        testNote(e.what(), testUncaught());
        try {
            Careful c{5};
            throw;
        } catch (std::exception& same) {
            testNote(same.what(), &same == &e);
        }
    }
    testNote("uncaught", testUncaught());
}

NOINLINE int deep(int n) {
    Local here(n);
    if (!n) throw n;
    const int below = deep(n - 1);
    testNote("skipped", n);
    return below + 1;
}
NOINLINE int returnsFromCatch(int what) {
    Local a(1);
    for (;;) {
        Local b(2);
        try {
            thrower(what);
        } catch (int) {
            return what;
        } catch (Value&) {
            what = 5;
            continue;
        } catch (...) {
            break;
        }
    }
    return -1;
}

struct Part {
    Local a{1};
    Local b;
    Part(int i) : b(i) {
        if (i == 3) throw Value(i);
    }
};
struct Whole : Part {
    Part more;
    Whole(int i) try : Part(2), more(i) {
        testNote("built", i);
    } catch (Value& v) {
        testNote("not built", v.id);
    } // Throws again by itself.
};
void constructors() {
    for (int i = 2; i < 4; i++) {
        try {
            Whole w(i);
        } catch (Value& v) {
            testNote("caught", v.id);
        }
        try {
            Part parts[3]{4, i, 5};
        } catch (Value& v) {
            testNote("array", v.id);
        }
    }
}

NOINLINE void onStack(int size) { // The frame's size is not known to the compiler.
    volatile char* p = static_cast<char*>(alloca(size_t(size)));
    p[0] = 7;
    p[size - 1] = 8;
    Local here(size);
    try {
        volatile char* q = static_cast<char*>(alloca(size_t(size) * 2));
        q[0] = 1;
        thrower(size % 2 ? 5 : 0);
    } catch (int i) {
        testNote("int", i + p[0] + p[size - 1]);
    } catch (Value& v) {
        testNote("Value", v.id + p[0] + p[size - 1]);
    }
}
// Throwing out of a catch block of such a function is left out: clang's unwind data for it is wrong.
NOINLINE void through(int size) {
    volatile char* p = static_cast<char*>(alloca(size_t(size)));
    p[0] = 7;
    Local here(size);
    thrower(size % 2 ? 5 : 0);
    testNote("skipped", p[0]);
}
NOINLINE void largeFrame() {
    volatile char big[700000];
    big[0] = 3;
    big[699999] = 4;
    Local here(1);
    try {
        thrower(1);
    } catch (Derived& d) {
        testNote("big", d.id + big[0] + big[699999]);
    }
}
NOINLINE double inRegisters(double a, double b, int n) {
    double sum = 0, product = 1;
    long long x = n, y = n * 2, z = n * 3;
    for (int i = 0; i < n; i++) {
        a += 0.25;
        b *= 1.5;
        try {
            if (i % 3 != 1) thrower(i % 2 ? 5 : 10);
            x += y ^ z;
        } catch (int v) {
            sum += v + a;
            y++;
        } catch (double v) {
            product += v * b;
            z -= x;
        }
    }
    return sum + product + double(x + y + z);
}

NOINLINE std::exception_ptr keep(int what) {
    try {
        thrower(what);
    } catch (...) {
        return std::current_exception();
    }
    return {};
}
void pointers() {
    std::exception_ptr first = keep(1), second = keep(13), number = keep(5), none, copy = first;
    testNote("set", bool(first) + 2 * bool(second) + 4 * bool(none) + 8 * bool(std::current_exception()));
    for (int i = 0; i < 2; i++) {
        try {
            Local here(i);
            std::rethrow_exception(first);
        } catch (Value& v) {
            testNote("kept", v.id);
            v.id += 10 * (i + 1) - 10; // A copy of its own on Windows, the same object here.
        }
    }
    first = second;
    copy = none;
    copy = first;
    try {
        try {
            std::rethrow_exception(copy);
        } catch (std::exception& e) {
            testNote(e.what(), 1);
            std::rethrow_exception(number);
        }
    } catch (int i) {
        testNote("number", i);
        number = std::current_exception();
    }
    number = number;
}

struct A {
    int a = 1;
    virtual ~A() {}
};
struct B {
    int b = 2;
    virtual ~B() {}
};
struct C : A, B {
    int c = 3;
};
struct D : private A, public B {
    int d = 4;
    A* hidden() { return this; }
};
struct V1 : virtual A {};
struct V2 : virtual A {};
struct E : V1, V2, B {
    int e = 5;
};
struct F : C, V1 {}; // A twice.
struct G : V1, C {};
template <class T>
NOINLINE T* cast(auto* p) {
    return dynamic_cast<T*>(p);
}
NOINLINE int unrelated(A& a) {
    return dynamic_cast<D&>(a).d;
}
void casts() {
    C c;
    D d;
    E e;
    F f;
    G g;
    A* ca = &c;
    B* cb = &c;
    testNote("down", (cast<C>(ca) == &c) + 2 * (cast<C>(cb) == &c));
    testNote("across", (cast<B>(ca) == cb) + 2 * (cast<A>(cb) == ca));
    testNote("private", (cast<D>(static_cast<B*>(&d)) == &d) + 2 * !cast<A>(static_cast<B*>(&d)) + 4 * !cast<D>(d.hidden()) +
                            8 * !cast<B>(d.hidden()));
    A* ea = &e;
    testNote("virtual", (cast<E>(ea) == &e) + 2 * (cast<V1>(ea) == &e) + 4 * (cast<V2>(ea) == static_cast<V2*>(&e)) +
                            8 * (cast<B>(ea) == static_cast<B*>(&e)) + 16 * (cast<A>(static_cast<B*>(&e)) == ea) + 32 * !cast<C>(ea));
    A* fa = static_cast<C*>(&f);
    testNote("double", (cast<F>(fa) == &f) + 2 * !cast<A>(static_cast<B*>(&f)) + 4 * (cast<V1>(fa) == static_cast<V1*>(&f)) +
                           8 * (cast<C>(static_cast<A*>(static_cast<V1*>(&f))) == static_cast<C*>(&f)));
    testNote("mixed", (cast<G>(static_cast<B*>(&g)) == &g) + 2 * !cast<A>(static_cast<B*>(&g)));
    testNote("null", !cast<B>(static_cast<A*>(nullptr)));
    testNote("typeid", (typeid(C) == typeid(C)) + 2 * (typeid(C) == typeid(F)));
    try {
        Local here(1);
        testNote("wrong", unrelated(c));
    } catch (std::bad_cast& e) {
        testNote("bad_cast", dynamic_cast<std::exception*>(&e) == &e);
    }
    try {
        unrelated(c);
    } catch (std::exception copy) {
        testNote("exception", copy.what() != nullptr);
    }
}

NOINLINE void maybe(bool yes) { // An object that exists only on one path.
    Local a(1);
    try {
        const Local& b = yes ? Local(2) : Local(3);
        thrower(b.id == 2 ? 0 : 5);
    } catch (int i) {
        testNote("int", i);
    }
}
struct Picky { // Copying it can fail.
    int id;
    explicit Picky(int i) : id(i) { testLive(1); }
    Picky(const Picky& other) : id(other.id) {
        if (id > 1) throw id;
        testLive(1);
    }
    ~Picky() { testLive(-1); }
};
void failsInTheThrow() {
    for (int i = 1; i < 3; i++) {
        try {
            Picky p(i);
            Local here(i);
            throw static_cast<const Picky&>(p);
        } catch (const Picky& p) {
            testNote("copied", p.id);
        } catch (int n) {
            testNote("not copied", n);
        }
    }
}
} // namespace

API const int scenarioCount = 53;
API void scenario(int index) {
    if (index < 16) return byReference(index);
    if (index < 32) return byValue(index - 16);
    switch (index) {
    case 32: return rethrows();
    case 33: return replaces();
    case 34: return nested();
    case 35: return destructorsThatCatch();
    case 36:
        try {
            testNote("deep", deep(60));
        } catch (int i) {
            testNote("deep", i);
        }
        return;
    case 37: return testNote("returned", returnsFromCatch(0));
    case 38: return testNote("returned", returnsFromCatch(10));
    case 39: return constructors();
    case 40: return onStack(501);
    case 41: return onStack(400);
    case 42:
    case 43:
        try {
            through(3000 + index);
        } catch (int i) {
            testNote("from stack", i);
        } catch (Value& v) {
            testNote("from stack", v.id);
        }
        return;
    case 44: return largeFrame();
    case 45: return testNote("sum", int(inRegisters(1.5, 2.5, 24) * 8));
    case 46: return pointers();
    case 47: return casts();
    case 48: return failsInTheThrow();
    case 49:
    case 50:
        try {
            maybe(index == 49);
        } catch (Value& v) {
            testNote("maybe", v.id);
        }
        return;
    case 51: { // A program that throws all the time.
        int sum = 0;
        for (int i = 0; i < 200; i++) {
            try {
                if (i % 2) throw Value(i);
                throw i;
            } catch (int n) {
                sum += n;
            } catch (Value v) {
                sum -= v.id;
            }
        }
        return testNote("sum", sum);
    }
    case 52: { // Something that is thrown while nothing is caught must not disturb what is current.
        try {
            thrower(5);
        } catch (...) {
            std::exception_ptr outer = std::current_exception();
            {
                Careful c{0};
            }
            try {
                std::rethrow_exception(outer);
            } catch (int i) {
                testNote("current", i);
            }
        }
        return;
    }
    }
}
