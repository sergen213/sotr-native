#include "streams_test.hpp"

namespace {
using Base = std::ios_base;
int status(const std::ios& ios) { // The bits have other numbers on Linux.
    const auto state = ios.rdstate();
    return (state & Base::eofbit ? 1 : 0) + (state & Base::failbit ? 2 : 0) + (state & Base::badbit ? 4 : 0);
}
NOINLINE void say(std::ostream& out, Memory& memory) {
    testNote(memory.text(), status(out));
}
void numbers() {
    static const int radices[]{Base::dec, Base::oct, Base::hex, 0}, sides[]{0, Base::left, Base::right, Base::internal},
        extras[]{0, Base::showbase, Base::showpos, Base::uppercase | Base::showbase};
    for (int radix : radices)
        for (int side : sides)
            for (int extra : extras) {
                Output out;
                auto next = [&] {
                    out << "|";
                    out.width(12);
                };
                out.flags(decltype(out.flags())(radix | side | extra));
                out.fill('*');
                next(), out << 0;
                next(), out << -1234;
                next(), out << 1234u;
                next(), out << -9223372036854775807ll - 1;
                next(), out << 18446744073709551615ull;
                next(), out << static_cast<int>(0x7fffffff);
                next(), out << "text";
                out << 7 << "." << 8;
                say(out, out.memory);
            }
}
void floats() {
    static const int styles[]{0, Base::fixed, Base::scientific, Base::fixed | Base::scientific}, extras[]{0, Base::showpos | Base::showpoint, Base::uppercase};
    static const int precisions[]{0, 1, 6, 40};
    static const float values[]{0.0f, 1.5f, -0.1f, 1e30f, 123456.789f, 1e-7f, 1.0f / 3, 1e38f * 10};
    for (int style : styles) {
        const bool hex = style == (Base::fixed | Base::scientific); // Linux fills between sign and 0x, Microsoft after both.
        for (int extra : extras)
            for (int precision : precisions) {
                Output out;
                out.flags(decltype(out.flags())(style | extra | (hex ? 0 : int(Base::internal))));
                out << std::setprecision(precision);
                for (float value : values) {
                    out << " ";
                    out.width(15);
                    out << value;
                }
                say(out, out.memory);
            }
    }
}
void manipulators() {
    Output out;
    out << std::hex << 255 << std::endl << 16 << std::endl;
    testNote("syncs", out.memory.syncs);
    out.put('x').write("yz\0w", 4).flush();
    out << "end";
    say(out, out.memory);
}
void reading() {
    Stream s;
    s << "0123456789abcdefghij" << 42;
    char text[64]{};
    testNote("tell", int(s.tellg()));
    s.read(text, 8);
    testNote(text, int(s.gcount()));
    testNote("tell", int(s.tellg()));
    s.seekg(-4, Base::cur).read(text, 3);
    testNote(text, status(s));
    s.seekg(-2, Base::end).read(text, 3);
    testNote("end", int(s.gcount()) * 10 + status(s));
    testNote("tell", int(s.tellg()));
    s.clear();
    s.seekg(0, Base::beg).read(text, 22);
    testNote(text, status(s));
    s.seekg(100, Base::beg);
    testNote("beyond", status(s));
    s.read(text, 1);
    testNote("nothing", int(s.gcount()));
}
void full() {
    Output out;
    out.memory.limit = 20;
    for (int i = 0; i < 10; i++) out << 123 << "45";
    testNote(out.memory.text(), out.bad()); // Linux also sets the fail bit in operations on a bad stream.
    out.clear();
    out.memory.limit = -1;
    out.flush();
    testNote("sync", out.bad());
    Plain none(nullptr);
    none << 1 << "a";
    none.put('a').flush();
    testNote("none", none.bad());
}
void tied() {
    Output first, second;
    second.tie(&first);
    first << "waiting";
    second << 1;
    testNote("synced", first.memory.syncs > 1);
    second.tie(nullptr);
    second << 2 << "3";
    say(second, second.memory);
    Output units;
    units.flags(units.flags() | Base::unitbuf);
    const int before = units.memory.syncs;
    units << 1 << "2";
    units.put('3');
    testNote("each", units.memory.syncs - before >= 3);
}

struct Thrower : Output { // Its buffer throws.
    struct Buffer : Memory {
        int overflow(int) override { throw 17; }
        int underflow() override { throw Value(18); }
        int sync() override { throw 19; }
    } buffer;
    Plain out{&buffer};
};
template <class F>
NOINLINE void attempts(const char* what, F&& body) {
    try {
        Local here(1);
        body();
        testNote(what, 0);
    } catch (int i) {
        testNote(what, i);
    } catch (Value& v) {
        testNote(what, v.id);
    } catch (Base::failure& e) {
        testNote("failure", dynamic_cast<std::exception*>(&e) == &e);
    }
}
void throwingBuffers() {
    Thrower quiet, loud;
    loud.out.exceptions(Base::badbit);
    Thrower* const both[]{&quiet, &loud};
    for (auto* t : both) {
        attempts("int", [&] { t->out << 5; });
        testNote("state", status(t->out));
        t->out.clear();
        attempts("text", [&] { t->out << "abc"; });
        t->out.clear();
        attempts("put", [&] { t->out.put('a'); });
        t->out.clear();
        attempts("flush", [&] { t->out.flush(); });
        t->out.clear();
        attempts("sputn", [&] { t->buffer.sputn("abc", 3); });
        attempts("sputc", [&] { t->buffer.sputc('a'); });
    }
    testNote("uncaught", testUncaught());
}
void throwingStates() {
    Stream s;
    s.exceptions(Base::badbit | Base::failbit);
    char c;
    attempts("read", [&] { s.read(&c, 1); });
    testNote("state", status(s));
    attempts("clear", [&] { s.clear(Base::eofbit); });
    attempts("set", [&] { s.setstate(Base::failbit); });
    attempts("mask", [&] { s.exceptions(Base::eofbit); });
    try {
        s.clear(Base::eofbit);
    } catch (std::system_error& e) {
        testNote("system_error", int(e.what() != nullptr));
    }
}
} // namespace

API const int streamScenarioCount = 9;
API void streamScenario(int index) {
    switch (index) {
    case 0: return numbers();
    case 1: return floats();
    case 2: return manipulators();
    case 3: return reading();
    case 4: return full();
    case 5: return tied();
    case 6: return throwingBuffers();
    case 7: return throwingStates();
    case 8: { // Deleted through a base class.
        std::ostream* a = new Output;
        std::iostream* b = new Stream;
        *a << 1;
        *b << 2;
        delete a;
        delete static_cast<Base*>(b);
    }
    }
}
