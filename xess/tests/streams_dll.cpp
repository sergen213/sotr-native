#include "streams_test.hpp"

// What has no counterpart on Linux: Microsoft's own helper functions and the insides of its locale.
extern "C" int _fltused = 0;
extern void* const typeInfoTable __asm__("??_7type_info@@6B@"); // Every type descriptor names it, nothing here uses it.
void* const typeInfoTable = nullptr;
void* operator new(size_t size) { return testAllocate(size); }
void operator delete(void* p) noexcept { testFree(p); }
void operator delete(void* p, size_t) noexcept { testFree(p); }

namespace {
struct Upper : std::ctype_base { // A facet of the DLL, with an id of its own.
    static std::locale::id id;
    Upper() { testLive(1); }
    ~Upper() override { testLive(-1); }
    static size_t _Getcat(const std::locale::facet** out, const std::locale*) {
        if (out && !*out) *out = new Upper;
        return 2;
    }
    virtual int answer() const { return 42; }
};
std::locale::id Upper::id;

template <class E>
NOINLINE void thrown(const char* what, void (*function)(), int (*code)(const E&) = [](const E&) { return 0; }) {
    try {
        Local here(1);
        function();
    } catch (const E& e) {
        testNote(e.what(), code(e));
    }
    try {
        function();
    } catch (const std::exception& e) {
        testNote(what, dynamic_cast<const E*>(&e) != nullptr);
    }
    try {
        function();
    } catch (std::exception e) { // Cut down to the base class, with a text of its own.
        testNote(e.what(), 0);
    }
}
struct Converter : std::codecvt<wchar_t, char, _Mbstatet> { // As std::codecvt_utf8 derives from it.
    ~Converter() override {}
};
} // namespace

API void locales() {
    {
        std::locale classic, copy = classic;
        testNote(classic.name(), 0);
        testNote("missing", classic.find(Upper::id) == nullptr);
        testNote("made", static_cast<const Upper&>(std::use_facet<Upper>(classic)).answer());
        testNote("kept", &std::use_facet<Upper>(classic) == &std::use_facet<Upper>(copy));
        std::locale with(classic, new Upper);
        std::locale again = with;
        testNote("own", &std::use_facet<Upper>(again) != &std::use_facet<Upper>(classic));
        testNote("others", &std::use_facet<std::ctype<char>>(with) == &std::use_facet<std::ctype<char>>(classic));
    }
    std::locale where;
    auto& type = std::use_facet<std::ctype<char>>(where);
    char text[]{"Ab1z@ "}, other[8]{};
    type.tolower(text, text + 6);
    testNote(text, type.tolower('Q'));
    type.toupper(text, text + 6);
    testNote(text, type.toupper('q'));
    type.narrow(text, text + 6, '?', other);
    testNote(other, type.widen('w') + type.narrow('n', '?'));
    const char letters4[]{"wideabcdef"};
    type.widen(letters4, letters4 + 4, other);
    testNote(other, 0);
    testNote("kinds", type.is(0x103, 'x') + 2 * type.is(4, '7') + 4 * type.is(0x48, ' ') + 8 * type.is(0x48, '\n') + 16 * !type.is(0x103, '7'));
    const std::locale::facet* made = nullptr;
    testNote("category", int(std::ctype<char>::_Getcat(&made)));
    auto* counted = const_cast<std::locale::facet*>(made);
    counted->_Incref();
    delete counted->_Decref();

    _Mbstatet state{};
    auto& same = std::use_facet<std::codecvt<char, char, _Mbstatet>>(where);
    const char* read = nullptr;
    char* written = nullptr;
    testNote("noconv", same.always_noconv() && same.in(state, text, text + 6, read, other, other + 8, written) == 3 &&
                           same.out(state, text, text + 6, read, other, other + 8, written) == 3 && same.unshift(state, other, other + 8, written) == 3 &&
                           same.length(state, text, text + 6, 4) == 4 && same.max_length() == 1);
    auto& wide = std::use_facet<std::codecvt<wchar_t, char, _Mbstatet>>(where);
    wchar_t letters[4];
    wchar_t* end = nullptr;
    testNote("wide", wide.in(state, letters4 + 4, letters4 + 10, read, letters, letters + 4, end) == 1 && end == letters + 4 && letters[3] == L'd');
    const wchar_t* from = nullptr;
    letters[2] = 0x100;
    testNote("narrow", wide.out(state, letters, letters + 4, from, other, other + 8, written) == 2 && from == letters + 2 && other[1] == 'b');
    testNote("derived", !wide.always_noconv() && wide.encoding() == 1);
    std::codecvt_base* owner = new Converter;
    delete owner;

    std::_Locinfo info;
    testNote(info._Gettrue(), info._Getcoll().page == 0 && info._Getcvt().longest == 1 && info._Getcvt().classic);
    testNote(info._Getfalse(), info._W_Getdays()[1]);
    std::_Yarn<char> yarn;
    yarn = "text";
    yarn = yarn.c_str();
    testNote(yarn.c_str(), 0);
    yarn = nullptr;
    testNote(yarn.c_str(), 0);
}
API void helpers() {
    thrown<std::length_error>("length_error", [] { std::_Xlength_error("too long"); });
    thrown<std::out_of_range>("out_of_range", [] { std::_Xout_of_range("too far"); });
    thrown<std::invalid_argument>("invalid_argument", [] { std::_Xinvalid_argument("no number"); });
    thrown<std::bad_alloc>("bad_alloc", [] { std::_Xbad_alloc(); });
    thrown<std::bad_function_call>("bad_function_call", [] { std::_Xbad_function_call(); });
    thrown<std::regex_error>("regex_error", [] { std::_Xregex_error(std::regex_constants::error_escape); }, [](auto& e) { return e.code; });
    thrown<std::future_error>("future_error", [] { std::_Throw_future_error(std::error_code{3, nullptr}); }, [](auto& e) { return e.code.value; });
    thrown<std::system_error>("system_error", [] { std::_Throw_C_error(3); }, [](auto& e) { return e.code.value; });
    thrown<std::system_error>("system_error", [] { std::_Throw_Cpp_error(5); }, [](auto& e) { return e.code.value; });
    try {
        std::_Throw_Cpp_error(1);
    } catch (const std::system_error& e) {
        auto& category = *e.code.category;
        testNote(category.name(), int(category.number));
        testNote(category.message(2).c_str(), 0);
        testNote(category.message(138).c_str(), category.message(7777).size);
        const std::error_code same = category.default_error_condition(5);
        testNote("equivalent", category.equivalent(5, same) + 2 * category.equivalent(same, 5) + 4 * !category.equivalent(6, same) + 8 * !category.equivalent(same, 6));
    }
    try {
        Output out;
        out.exceptions(std::ios_base::badbit);
        out.clear(std::ios_base::badbit);
    } catch (const std::ios_base::failure& e) {
        testNote(e.what(), e.code.value);
        testNote(e.code.category->name(), int(e.code.category->number));
        testNote(e.code.category->message(1).c_str(), 0);
    }
    std::exception_ptr p;
    try {
        std::_Xlength_error("kept");
    } catch (...) {
        p = std::current_exception();
    }
    try {
        std::_Rethrow_future_exception(p);
    } catch (std::length_error& e) {
        testNote(e.what(), 1);
    }
    testNote(std::_Syserror_map(140), std::_Winerror_map(2) + std::_Winerror_map(10061) + std::_Winerror_map(424242));
}
API void pointersAndErrors() {
    Output out;
    out << reinterpret_cast<const void*>(size_t(0xABCDEF012)) << " " << static_cast<const void*>(nullptr);
    testNote(out.memory.text(), 0);
    std::cerr << "from " << 1 << " DLL" << std::endl;
}

IMPORT void _purecall();
API void givesUp() { // Not an exception: the stream must not swallow it.
    struct Buffer : Memory {
        int overflow(int) override {
            _purecall();
            return 0;
        }
    } buffer;
    Plain out(&buffer);
    out << 1;
    testNote("wrong", 0);
}
IMPORT size_t fwrite(const void*, size_t, size_t, FILE*);
IMPORT size_t fread(void*, size_t, size_t, FILE*);
IMPORT int fclose(FILE*);
struct File : std::streambuf { // As std::filebuf, with a buffer of its own.
    FILE* file;
    char buffer[16];
    File(const char* path, int mode) : file(std::_Fiopen(path, mode, 64)) {}
    ~File() override {
        sync();
        if (file) fclose(file);
    }
    int overflow(int c) override {
        if (sync()) return -1;
        setp(buffer, buffer, buffer + sizeof(buffer));
        *_Pninc() = char(c);
        return c;
    }
    int sync() override {
        const size_t size = size_t(pptr() - pbase());
        const bool whole = !size || fwrite(pbase(), 1, size, file) == size;
        setp(buffer, buffer, buffer);
        return whole ? 0 : -1;
    }
    int underflow() override {
        const size_t size = fread(buffer, 1, sizeof(buffer), file);
        setg(buffer, buffer, buffer + size);
        return size ? static_cast<unsigned char>(buffer[0]) : -1;
    }
};
API void roundTrip(int) { // Numbers into a text, into a file, and back.
    Output text;
    for (int i = 0; i < 100; i++) text << i * i - 50 << " " << i * 0.25f << (i % 10 == 9 ? "\n" : "; ");
    const char* const expected = text.memory.text();
    long long size = 0;
    while (expected[size]) size++;
    {
        File file("streams_round_trip.txt", std::ios_base::out | std::ios_base::binary);
        Plain out(&file);
        out.write(expected, size).flush();
        testNote("written", out.good() && size > 1000);
    }
    File file("streams_round_trip.txt", std::ios_base::in | std::ios_base::binary);
    struct In : std::iostream {
        explicit In(std::streambuf* buffer) : std::iostream(buffer) {}
    } in(&file);
    char* const copy = static_cast<char*>(operator new(4096));
    in.read(copy, 4096);
    bool same = in.gcount() == size;
    for (long long i = 0; same && i < size; i++) same = copy[i] == expected[i];
    testNote("read", same);
    testNote("end", in.rdstate());
    copy[24] = 0;
    testNote(copy, 0);
    operator delete(copy);
}
API void benchmark(int count) {
    for (int i = 0; i < count; i++) {
        char room[64];
        struct Fixed : std::streambuf {
            Fixed(char* p) { setp(p, p, p + 64); }
        } buffer(room);
        Plain out(&buffer);
        out << "number " << i;
        out.put(';');
    }
}

// std::function<void()>, for the PPL.
struct Callable {
    virtual Callable* copy(void*) const = 0;
    virtual Callable* move(void*) = 0;
    virtual void call() = 0;
    virtual const type_info& type() const = 0;
    virtual void destroy(bool) = 0;
    virtual const void* get() const = 0;
};
namespace std {
template <class T>
class function;
template <>
class function<void()> {
public:
    function(int what, bool large);
    ~function() {
        if (target) target->destroy(static_cast<void*>(target) != this);
    }
    void* inside[7];
    Callable* target;
};
} // namespace std
struct Work final : Callable {
    int what;
    explicit Work(int w) : what(w) { testLive(1); }
    ~Work() { testLive(-1); }
    Callable* copy(void*) const override { return nullptr; }
    Callable* move(void*) override { return nullptr; }
    void call() override {
        Local here(what);
        if (what == 3) throw Value(what);
    }
    const type_info& type() const override { return typeid(Work); }
    void destroy(bool free) override {
        this->~Work();
        if (free) operator delete(this);
    }
    const void* get() const override { return &what; }
};
std::function<void()>::function(int what, bool large) : target(large ? new Work(what) : new (inside) Work(what)) {}
namespace Concurrency {
namespace details {
class _ContextCallback {
public:
    SHARED void _CallInContext(std::function<void()>, bool) const;
    void* context;
};
} // namespace details
} // namespace Concurrency
API void tasks() {
    Concurrency::details::_ContextCallback context{};
    context._CallInContext(std::function<void()>(1, false), false);
    context._CallInContext(std::function<void()>(2, true), true);
    for (int large = 0; large < 2; large++) {
        try {
            context._CallInContext(std::function<void()>(3, large), false);
        } catch (Value& v) {
            testNote("from a task", v.id);
        }
    }
}
