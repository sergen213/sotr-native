#pragma once
#include "exceptions_test.hpp"

// The scenarios run in a DLL on our msvcp140 and natively on libstdc++, and must print the same.
#ifdef _WIN32
#define SHARED __declspec(dllimport)
struct _Mbstatet {
    unsigned long character;
    unsigned short byte, state;
};
struct _Collvec {
    unsigned page;
    wchar_t* locale;
};
struct _Cvtvec {
    unsigned page, longest;
    int classic;
    unsigned char lead[32];
};
struct _iobuf;
typedef _iobuf FILE;
void* operator new(size_t);

// The parts of Microsoft's STL that the exports serve: the same members in the same order, with the inlined
// functions that matter here. Only what XeSS imports is imported.
namespace std {
SHARED bool uncaught_exception();
SHARED FILE* _Fiopen(const char*, int, int);
SHARED const char* _Syserror_map(int);
SHARED int _Winerror_map(int);

class error_category;
class error_code {
public:
    int value;
    const error_category* category;
};
struct string { // Enough of it for error_category::message.
    union {
        char inside[16];
        char* outside;
    };
    size_t size, capacity;
    ~string() {
        if (capacity > 15) testFree(outside);
    }
    const char* c_str() const { return capacity > 15 ? outside : inside; }
};
class error_category {
public:
    virtual ~error_category();
    virtual const char* name() const = 0;
    virtual string message(int) const = 0;
    virtual error_code default_error_condition(int) const;
    virtual bool equivalent(int, const error_code&) const;
    virtual bool equivalent(const error_code&, int) const;
    size_t number;
};
class logic_error : public exception {
public:
    using exception::exception;
};
class length_error : public logic_error {};
class out_of_range : public logic_error {};
class invalid_argument : public logic_error {};
class bad_alloc : public exception {};
class bad_function_call : public exception {};
class _System_error : public runtime_error {
public:
    error_code code;
};
class system_error : public _System_error {};
class future_error : public logic_error {
public:
    error_code code;
};
class regex_error : public runtime_error {
public:
    int code;
};
namespace regex_constants {
enum error_type { error_collate, error_ctype, error_escape };
}
[[noreturn]] SHARED void _Xbad_alloc();
[[noreturn]] SHARED void _Xbad_function_call();
[[noreturn]] SHARED void _Xinvalid_argument(const char*);
[[noreturn]] SHARED void _Xlength_error(const char*);
[[noreturn]] SHARED void _Xout_of_range(const char*);
[[noreturn]] SHARED void _Xregex_error(regex_constants::error_type);
[[noreturn]] SHARED void _Throw_C_error(int);
[[noreturn]] SHARED void _Throw_Cpp_error(int);
[[noreturn]] SHARED void _Throw_future_error(const error_code&);
[[noreturn]] SHARED void _Rethrow_future_exception(exception_ptr);

template <class T>
struct char_traits {};
template <class State>
class fpos {
public:
    fpos(long long o = 0) : offset(o), file(0), state{} {}
    operator long long() const { return offset + file; }

private:
    long long offset, file;
    State state;
};

class _Lockit {
public:
    SHARED explicit _Lockit(int);
    SHARED ~_Lockit();

private:
    int kind;
};
template <class T>
class _Yarn {
public:
    _Yarn() : text(nullptr), empty(0) {}
    SHARED _Yarn& operator=(const T*);
    SHARED const T* c_str() const;
    ~_Yarn() { testFree(text); }

private:
    T* text;
    T empty;
};
class _Locinfo {
public:
    SHARED _Locinfo(const char* = "C");
    SHARED ~_Locinfo();
    SHARED _Collvec _Getcoll() const;
    SHARED _Cvtvec _Getcvt() const;
    SHARED const char* _Getfalse() const;
    SHARED const char* _Gettrue() const;
    SHARED const unsigned short* _W_Getdays() const;

private:
    _Lockit lock;
    void* texts[12];
};
class _Facet_base {
public:
    virtual ~_Facet_base() {}
    virtual void _Incref() = 0;
    virtual _Facet_base* _Decref() = 0;
};
class locale {
public:
    class id {
    public:
        SHARED operator size_t();
        size_t number;
    };
    class facet : public _Facet_base {
    public:
        SHARED void _Incref() override;
        SHARED _Facet_base* _Decref() override;

    protected:
        SHARED explicit facet(size_t references = 0);
        SHARED ~facet() override;

    private:
        unsigned references;
    };
    class _Locimp : public facet {
        friend locale;
        SHARED static _Locimp* _New_Locimp(const _Locimp&);
        SHARED static void _Locimp_Addfac(_Locimp*, facet*, size_t);

    public:
        facet** facets;
        size_t count;
        int categories;
        bool transparent;
        _Yarn<char> name;
    };
    locale() : shared(_Init(true)) {}
    locale(const locale& other) : shared(other.shared) { shared->_Incref(); }
    template <class Facet>
    locale(const locale& other, Facet* facet) : shared(_Locimp::_New_Locimp(*other.shared)) {
        _Locimp::_Locimp_Addfac(shared, facet, Facet::id);
    }
    ~locale() { delete shared->_Decref(); }
    const char* name() const { return shared->name.c_str(); }
    const facet* find(size_t number) const { return number < shared->count ? shared->facets[number] : nullptr; }

private:
    SHARED static _Locimp* _Init(bool);
    _Locimp* shared;
};
template <class Facet>
const Facet& use_facet(const locale& where) {
    _Lockit lock(0);
    static const locale::facet* made;
    const locale::facet* found = where.find(Facet::id);
    if (!found) {
        if (!made) Facet::_Getcat(&made, &where), const_cast<locale::facet*>(made)->_Incref();
        found = made;
    }
    return static_cast<const Facet&>(*found);
}
struct ctype_base : locale::facet {
    ctype_base(size_t references = 0) : facet(references) {}
};
template <class T>
class ctype;
template <>
class ctype<char> : public ctype_base {
public:
    bool is(short mask, char c) const { return table[static_cast<unsigned char>(c)] & mask; }
    SHARED char tolower(char) const;
    SHARED const char* tolower(char*, const char*) const;
    char toupper(char c) const { return do_toupper(c); }
    const char* toupper(char* from, const char* to) const { return do_toupper(from, to); }
    char widen(char c) const { return do_widen(c); }
    const char* widen(const char* from, const char* to, char* out) const { return do_widen(from, to, out); }
    char narrow(char c, char other) const { return do_narrow(c, other); }
    const char* narrow(const char* from, const char* to, char other, char* out) const { return do_narrow(from, to, other, out); }
    SHARED static locale::id id;
    SHARED static size_t _Getcat(const locale::facet** = nullptr, const locale* = nullptr);

protected:
    virtual char do_tolower(char) const;
    virtual const char* do_tolower(char*, const char*) const;
    virtual char do_toupper(char) const;
    virtual const char* do_toupper(char*, const char*) const;
    virtual char do_widen(char) const;
    virtual const char* do_widen(const char*, const char*, char*) const;
    virtual char do_narrow(char, char) const;
    virtual const char* do_narrow(const char*, const char*, char, char*) const;

private:
    unsigned page;
    const short* table;
    int owned;
    wchar_t* localeName;
};
class codecvt_base : public locale::facet {
public:
    enum { ok, partial, error, noconv };
    codecvt_base(size_t references = 0) : facet(references) {}
    SHARED bool always_noconv() const;
    int max_length() const { return do_max_length(); }
    int encoding() const { return do_encoding(); }

protected:
    virtual bool do_always_noconv() const { return false; }
    virtual int do_max_length() const { return 1; }
    virtual int do_encoding() const { return 1; }
};
template <class In, class Out, class State>
class codecvt : public codecvt_base {
public:
    SHARED explicit codecvt(size_t references = 0);
    SHARED int in(State&, const Out*, const Out*, const Out*&, In*, In*, In*&) const;
    SHARED int out(State&, const In*, const In*, const In*&, Out*, Out*, Out*&) const;
    SHARED int unshift(State&, Out*, Out*, Out*&) const;
    int length(State& state, const Out* from, const Out* to, size_t limit) const { return do_length(state, from, to, limit); }
    SHARED static locale::id id;
    static size_t _Getcat(const locale::facet**, const locale*) { return 2; } // The facets here are never missing.

protected:
    SHARED ~codecvt() override;
    virtual int do_in(State&, const Out*, const Out*, const Out*&, In*, In*, In*&) const { return error; }
    virtual int do_out(State&, const In*, const In*, const In*&, Out*, Out*, Out*&) const { return error; }
    virtual int do_unshift(State&, Out*, Out*, Out*&) const { return error; }
    virtual int do_length(State&, const Out*, const Out*, size_t) const { return 0; }
    _Cvtvec info;
};

class ios_base {
public:
    enum : int { eofbit = 1, failbit = 2, badbit = 4 };
    enum : int {
        skipws = 1, unitbuf = 2, uppercase = 4, showbase = 8, showpoint = 0x10, showpos = 0x20, left = 0x40, right = 0x80, internal = 0x100,
        dec = 0x200, oct = 0x400, hex = 0x800, scientific = 0x1000, fixed = 0x2000
    };
    enum : int { in = 1, out = 2, ate = 4, app = 8, trunc = 0x10, binary = 0x20 };
    enum : int { beg, cur, end };
    class failure : public system_error {};
    virtual ~ios_base() {}
    int rdstate() const { return state; }
    bool good() const { return !state; }
    bool bad() const { return state & badbit; }
    void flags(int f) { format = f; }
    int flags() const { return format; }
    void width(long long w) { wide = w; }
    long long width() const { return wide; }
    void mask(int m) { except = m; }

    size_t standard;

protected:
    ios_base() {}

private:
    int state, except, format;
    long long exact, wide;
    void *words, *callbacks;
    locale* place;
};
inline ios_base& hex(ios_base& ios) {
    ios.flags((ios.flags() & ~0xE00) | ios_base::hex);
    return ios;
}
template <class C, class T = char_traits<C>>
class basic_ostream;
template <class C, class T = char_traits<C>>
class basic_streambuf {
public:
    typedef fpos<_Mbstatet> pos_type;
    SHARED virtual ~basic_streambuf();
    SHARED locale getloc() const;
    SHARED int sputc(C);
    SHARED long long sputn(const C*, long long);
    int pubsync() { return sync(); }
    SHARED virtual void _Lock();
    SHARED virtual void _Unlock();

protected:
    SHARED basic_streambuf();
    SHARED C* eback() const;
    SHARED C* gptr() const;
    SHARED C* egptr() const;
    SHARED C* pbase() const;
    SHARED C* pptr() const;
    SHARED C* _Pninc();
    SHARED void _Init();
    void setg(C* first, C* next, C* last) { *atGetFirst = first, *atGetNext = next, *atGetCount = int(last - next); }
    void setp(C* first, C* next, C* last) { *atPutFirst = first, *atPutNext = next, *atPutCount = int(last - next); }

    virtual int overflow(int = -1) { return -1; }
    virtual int pbackfail(int = -1) { return -1; }
    SHARED virtual long long showmanyc();
    virtual int underflow() { return -1; }
    SHARED virtual int uflow();
    SHARED virtual long long xsgetn(C*, long long);
    SHARED virtual long long xsputn(const C*, long long);
    virtual pos_type seekoff(long long, int, int = 3) { return -1; }
    virtual pos_type seekpos(pos_type, int = 3) { return -1; }
    SHARED virtual basic_streambuf* setbuf(C*, long long);
    SHARED virtual int sync();
    SHARED virtual void imbue(const locale&);

private:
    C *getFirst, *putFirst, **atGetFirst, **atPutFirst;
    C *getNext, *putNext, **atGetNext, **atPutNext;
    int getCount, putCount, *atGetCount, *atPutCount;
    locale* place;
};
template <class C, class T = char_traits<C>>
class basic_ios : public ios_base {
public:
    SHARED virtual ~basic_ios();
    SHARED void clear(int = 0, bool = false);
    SHARED void setstate(int, bool = false);
    SHARED C widen(char) const;
    void exceptions(int m) {
        mask(m);
        clear(rdstate());
    }
    basic_streambuf<C, T>* rdbuf() const { return buffer; }
    basic_ostream<C, T>* tie() const { return tied; }
    void tie(basic_ostream<C, T>* stream) { tied = stream; }
    C fill() const { return filler; }
    void fill(C c) { filler = c; }

protected:
    SHARED basic_ios();

private:
    basic_streambuf<C, T>* buffer;
    basic_ostream<C, T>* tied;
    C filler;
};
template <class T>
struct _Smanip {
    _Smanip(void (*f)(ios_base&, T), T v) : function(f), value(v) {}
    void (*function)(ios_base&, T);
    T value;
};
SHARED _Smanip<long long> setprecision(long long);

#pragma vtordisp(push, 2)
template <class C, class T>
class basic_ostream : virtual public basic_ios<C, T> {
public:
    SHARED explicit basic_ostream(basic_streambuf<C, T>*, bool = false);
    SHARED virtual ~basic_ostream();
    SHARED void _Osfx();
    SHARED basic_ostream& operator<<(int);
    SHARED basic_ostream& operator<<(unsigned);
    SHARED basic_ostream& operator<<(unsigned long);
    SHARED basic_ostream& operator<<(long long);
    SHARED basic_ostream& operator<<(unsigned long long);
    SHARED basic_ostream& operator<<(float);
    SHARED basic_ostream& operator<<(const void*);
    SHARED basic_ostream& operator<<(basic_ostream& (*)(basic_ostream&));
    SHARED basic_ostream& operator<<(ios_base& (*)(ios_base&));
    SHARED basic_ostream& put(C);
    SHARED basic_ostream& write(const C*, long long);
    SHARED basic_ostream& flush();
};
template <class C, class T = char_traits<C>>
class basic_istream : virtual public basic_ios<C, T> {
public:
    SHARED explicit basic_istream(basic_streambuf<C, T>*, bool = false);
    SHARED virtual ~basic_istream();
    SHARED basic_istream& read(C*, long long);
    SHARED basic_istream& seekg(long long, int);
    SHARED fpos<_Mbstatet> tellg();
    long long gcount() const { return count; }

private:
    long long count;
};
#pragma vtordisp(pop)
template <class C, class T = char_traits<C>>
class basic_iostream : public basic_istream<C, T>, public basic_ostream<C, T> {
public:
    SHARED explicit basic_iostream(basic_streambuf<C, T>*);
    SHARED virtual ~basic_iostream();
};
SHARED extern basic_ostream<char> cerr;
typedef basic_ios<char> ios;
typedef basic_streambuf<char> streambuf;
typedef basic_ostream<char> ostream;
typedef basic_iostream<char> iostream;
inline ostream& operator<<(ostream& out, const _Smanip<long long>& m) {
    m.function(out, m.value);
    return out;
}
// As Microsoft inlines it into every program.
struct sentry {
    ostream& out;
    bool ok;
    explicit sentry(ostream& o) : out(o) {
        if (out.rdbuf()) out.rdbuf()->_Lock();
        if (out.good() && out.tie() && out.tie() != &out) out.tie()->flush();
        ok = out.good();
    }
    ~sentry() {
        if (!uncaught_exception()) out._Osfx();
        if (out.rdbuf()) out.rdbuf()->_Unlock();
    }
};
inline ostream& operator<<(ostream& out, const char* text) {
    int state = 0;
    long long size = 0;
    while (text[size]) size++;
    long long pad = out.width() <= size ? 0 : out.width() - size;
    const sentry s(out);
    if (!s.ok) {
        state = ios_base::badbit;
    } else {
        try {
            if ((out.flags() & (ios_base::left | ios_base::right | ios_base::internal)) != ios_base::left)
                for (; pad > 0; pad--)
                    if (out.rdbuf()->sputc(out.fill()) == -1) state |= ios_base::badbit;
            if (!state && out.rdbuf()->sputn(text, size) != size) state |= ios_base::badbit;
            for (; !state && pad > 0; pad--)
                if (out.rdbuf()->sputc(out.fill()) == -1) state |= ios_base::badbit;
            out.width(0);
        } catch (...) {
            out.setstate(ios_base::badbit, true);
        }
    }
    out.setstate(state);
    return out;
}
inline ostream& endl(ostream& out) {
    out.put(out.widen('\n'));
    out.flush();
    return out;
}
} // namespace std
#else
#include <iomanip>
#include <iostream>
#include <locale>
#include <system_error>
#endif

// Memory with a small window, so that the virtual functions run often.
class Memory : public std::streambuf {
public:
    ~Memory() override { testLive(-1); }
    Memory() { testLive(1); }
    const char* text() {
        sync();
        bytes[size] = 0;
        return bytes;
    }
    int syncs = 0;
    int limit = 4000;

protected:
    int overflow(int c) override {
        if (sync() == -1 || size >= limit) return -1;
        setp(window, window, window + sizeof(window));
        if (c != -1) *pptr() = char(c), advance();
        return c;
    }
    int underflow() override {
        sync();
        if (position >= size) return -1;
        const int part = size - position < 5 ? size - position : 5;
        setg(bytes + position, bytes + position, bytes + position + part);
        position += part;
        return static_cast<unsigned char>(*gptr());
    }
    int sync() override {
        syncs++;
        if (limit < 0) return -1;
        for (const char* p = pbase(); p != pptr(); p++) bytes[size++] = *p;
        setp(window, window, window);
        return 0;
    }
#ifdef _WIN32
    void advance() { _Pninc(); }
    pos_type seekoff(long long offset, int from, int) override {
#else
    void setp(char* first, char* next, char* last) { std::streambuf::setp(first, last), pbump(int(next - first)); }
    void advance() { pbump(1); }
    pos_type seekoff(std::streamoff offset, std::ios_base::seekdir from, std::ios_base::openmode) override {
#endif
        sync();
        const long long base = from == std::ios_base::beg ? 0 : from == std::ios_base::end ? size : position - (egptr() - gptr());
        if (base + offset < 0 || base + offset > size) return -1;
        position = int(base + offset);
        setg(nullptr, nullptr, nullptr);
        return position;
    }

private:
    char window[7];
    char bytes[4100];
    int size = 0, position = 0;
};
struct Stream : std::iostream { // As std::stringstream.
    Memory memory;
    Stream() : std::iostream(&memory) { clear(); }
};
struct Plain : std::ostream {
    explicit Plain(std::streambuf* buffer) : std::ostream(buffer) {}
};
struct Output : std::ostream { // As std::ofstream.
    Memory memory;
    Output() : std::ostream(&memory) { clear(); }
};
