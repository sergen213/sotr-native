#include "exceptions.hpp"
#include "win32.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// msvcp140's streams, locale and errors, for char and the "C" locale. The DLLs contain inlined parts of
// Microsoft's templates that read these objects, so their members, virtual tables and virtual bases lie
// exactly as in Microsoft's STL (https://github.com/microsoft/STL). The behaviour follows its sources.
namespace sotr::host {
std::span<const Export> threadExports(); // threads.cpp

namespace {
// ---- Stand-ins that may throw or call back into a DLL that throws.
// SOTR_THROWS(f) makes sotr_f, the stand-in for f(const Context* caller, ...) with the caller's registers.
template <class T>
T argument(const Context& caller, size_t i) {
    static constexpr Register order[]{RCX, RDX, R8, R9};
    if constexpr (std::is_same_v<T, float>)
        return std::bit_cast<float>(uint32_t(caller.xmm[i].low));
    else {
        const uint64_t raw = i < 4 ? caller.reg[order[i]] : reinterpret_cast<const uint64_t*>(caller.reg[RSP])[i];
        if constexpr (std::is_pointer_v<T>)
            return reinterpret_cast<T>(raw);
        else if constexpr (std::is_same_v<T, bool>)
            return uint8_t(raw);
        else
            return T(raw);
    }
}
template <class R, class... A>
void adapt(Context* caller, R (*function)(const Context*, A...)) {
    [&]<size_t... I>(std::index_sequence<I...>) {
        if constexpr (std::is_void_v<R>)
            function(caller, argument<A>(*caller, I)...);
        else
            caller->reg[RAX] = uint64_t(function(caller, argument<A>(*caller, I)...));
    }(std::index_sequence_for<A...>());
}
#define SOTR_THROWS(function)                       \
    } /* The stub must be visible to the linker. */ \
    SOTR_WITH_CONTEXT(sotr_##function, sotrDo_##function); \
    void sotrDo_##function(Context* caller) { adapt(caller, function); } \
    namespace {

// Saving all registers costs more than most calls do. SOTR_FAST(name, fast) makes the stand-in `name` for a
// function of up to three arguments: bool fast(a, b, c, uint64_t* result) does the usual case, and the answer
// false leads to the stub sotr_name instead, with the same arguments.
#define SOTR_FAST(name, fast)                                                                                          \
    }                                                                                                                  \
    extern "C" {                                                                                                       \
    [[gnu::visibility("hidden")]] void sotr_quick_##name();                                                            \
    [[gnu::visibility("hidden"), gnu::used]] MSABI bool sotrFast_##name(uint64_t a, uint64_t b, uint64_t c, uint64_t* result) { \
        return fast(a, b, c, result);                                                                                  \
    }                                                                                                                  \
    }                                                                                                                  \
    asm(".pushsection .text\n.globl sotr_quick_" #name "\n.hidden sotr_quick_" #name "\n.type sotr_quick_" #name       \
        ",@function\nsotr_quick_" #name ":\nsub $0x48,%rsp\nmov %rcx,0x20(%rsp)\nmov %rdx,0x28(%rsp)\nmov %r8,0x30(%rsp)\n" \
        "lea 0x38(%rsp),%r9\ncall sotrFast_" #name "\ntest %al,%al\nmov 0x38(%rsp),%rax\nmov 0x20(%rsp),%rcx\n"        \
        "mov 0x28(%rsp),%rdx\nmov 0x30(%rsp),%r8\nlea 0x48(%rsp),%rsp\njz sotr_" #name "\nret\n.size sotr_quick_" #name \
        ",.-sotr_quick_" #name "\n.popsection");                                                                       \
    namespace {

// A function that only calls virtual function number `slot` of its object. As a jump, exceptions pass it freely.
#define SOTR_VIRTUAL(name, slot)                                                                                    \
    }                                                                                                               \
    extern "C" [[gnu::visibility("hidden")]] void sotr_##name();                                                    \
    asm(".pushsection .text\n.globl sotr_" #name "\n.hidden sotr_" #name "\n.type sotr_" #name ",@function\nsotr_" #name \
        ":\nmov (%rcx),%rax\njmp *8*" #slot "(%rax)\n.size sotr_" #name ",.-sotr_" #name "\n.popsection");            \
    namespace {

template <class T = void>
T* at(const void* base, int64_t offset) {
    return reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(base) + offset);
}
template <class F>
void* address(F* function) {
    return reinterpret_cast<void*>(function);
}
template <class R = void, class... A>
R callVirtual(void* object, int slot, A... arguments) {
    using Method = R(MSABI*)(void*, A...); // Written inside the cast, GCC 13 loses the calling convention.
    return reinterpret_cast<Method>((*static_cast<void***>(object))[slot])(object, arguments...);
}
template <class F>
F* windows(const char* name) {
    return reinterpret_cast<F*>(standIn(name));
}
// The DLLs free some of our memory and we free some of theirs. Both sides use the same heap.
template <class T, class... A>
T* make(A&&... arguments) {
    void* memory = std::malloc(sizeof(T));
    if (!memory) escape("Out of memory");
    return new (memory) T{std::forward<A>(arguments)...};
}
// The entry in front of a virtual table describes the class for dynamic_cast. These classes do without.
template <size_t N>
struct Table {
    const void* locator = nullptr;
    void* functions[N];
};

// ---- Locks of the library itself. A thread can take one several times.
std::recursive_mutex locks[8];
MSABI int* lockitConstruct(int* self, int kind) {
    *self = kind & 7;
    locks[*self].lock();
    return self;
}
MSABI void lockitDestroy(int* self) { locks[*self].unlock(); }
struct LocaleLock {
    LocaleLock() { locks[0].lock(); }
    ~LocaleLock() { locks[0].unlock(); }
};

// ---- Facets and locales.
struct Facet { // Derived classes of the DLLs extend this.
    void* const* vtable;
    uint32_t references, padding = 0; // Derived members start after the padding.
};
enum FacetSlot { facetDelete, facetRetain, facetRelease, facetSlots };
void retain(Facet* facet) { std::atomic_ref(facet->references)++; }
bool dropped(Facet* facet) { return !--std::atomic_ref(facet->references); }
void release(Facet* facet) {
    if (facet && dropped(facet)) callVirtual<void*>(facet, facetDelete, 1);
}
MSABI void* deleteFacet(Facet* self, uint32_t mode) { // For the facets here, which own nothing.
    if (mode & 1) std::free(self);
    return self;
}
MSABI void retainFacet(Facet* self) { retain(self); }
MSABI Facet* releaseFacet(Facet* self) { return dropped(self) ? self : nullptr; } // Answers what to delete.
#define SOTR_FACET address(deleteFacet), address(retainFacet), address(releaseFacet)
const Table<facetSlots> facetTable{.functions = {SOTR_FACET}};
MSABI Facet* facetConstruct(Facet* self, size_t references) {
    self->vtable = facetTable.functions;
    self->references = uint32_t(references);
    return self;
}
MSABI void facetDestroy(Facet*) {}

struct Yarn { // A string of its own, or null.
    char* text;
    char empty;
};
MSABI Yarn* yarnAssign(Yarn* self, const char* text) {
    if (self->text == text) return self;
    std::free(self->text);
    self->text = text ? strdup(text) : nullptr;
    return self;
}
MSABI const char* yarnText(const Yarn* self) { return self->text ? self->text : &self->empty; }

struct Locimp : Facet { // What locale objects share.
    Facet** facets; // By the number in the facet's id.
    size_t count;
    int32_t categories;
    bool transparent;
    Yarn name;
};
static_assert(sizeof(Locimp) == 56);
struct Locale {
    Locimp* shared;
};
MSABI void* deleteLocimp(Locimp* self, uint32_t mode) {
    LocaleLock lock;
    for (size_t i = self->count; i--;) release(self->facets[i]);
    std::free(self->facets);
    std::free(self->name.text);
    if (mode & 1) std::free(self);
    return self;
}
const Table<facetSlots> locimpTable{.functions = {address(deleteLocimp), address(retainFacet), address(releaseFacet)}};

struct {
    uint64_t ctype, codecvt, wideCodecvt, numpunct, collate; // locale::id. 0: no number yet.
} ids;
MSABI size_t idNumber(uint64_t* id) {
    static uint64_t last = 0;
    LocaleLock lock;
    if (!*id) *id = ++last;
    return *id;
}
MSABI void addFacet(Locimp* self, Facet* facet, size_t number) {
    LocaleLock lock;
    if (number >= self->count) {
        const size_t count = std::max<size_t>(number + 1, 40);
        auto larger = static_cast<Facet**>(std::realloc(self->facets, count * sizeof(Facet*)));
        if (!larger) escape("Out of memory");
        std::fill(larger + self->count, larger + count, nullptr);
        self->facets = larger;
        self->count = count;
    }
    retain(facet);
    release(std::exchange(self->facets[number], facet));
}
MSABI Locimp* copyLocimp(const Locimp& from) {
    LocaleLock lock;
    auto copy = make<Locimp>(Facet{locimpTable.functions, 1}, nullptr, 0u, from.categories, from.transparent);
    yarnAssign(&copy->name, from.name.text);
    for (size_t i = 0; i < from.count; i++)
        if (from.facets[i]) addFacet(copy, from.facets[i], i);
    return copy;
}

// The kinds of a character, for ctype<char>. The numbers are those of Microsoft's C runtime.
struct Kinds {
    enum : int16_t { upper = 1, lower = 2, digit = 4, space = 8, punctuation = 16, control = 32, blank = 64, hex = 128, alpha = 256 };
    int16_t of[256]{};
    constexpr Kinds() {
        for (int c = 0; c < 128; c++) {
            const int small = c | 32;
            int16_t& kind = of[c];
            if (c < 32 || c == 127) kind = control;
            if (c >= 9 && c <= 13) kind |= space;
            if (c == ' ') kind = space | blank;
            if (c == '\t') kind |= blank;
            if (c > 32 && c < 127) kind = punctuation;
            if (c >= '0' && c <= '9') kind = digit | hex;
            if (small >= 'a' && small <= 'z') kind = alpha | (c & 32 ? lower : upper) | (small <= 'f' ? hex : 0);
        }
    }
};
constexpr Kinds kinds;
struct Ctype : Facet { // ctype<char>
    uint32_t page = 0;
    const int16_t* table = kinds.of;
    int32_t owned = 0; // Nothing to free in here.
    void* localeName = nullptr;
};
static_assert(sizeof(Ctype) == 48);
char small(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }
char capital(char c) { return c >= 'a' && c <= 'z' ? char(c - 32) : c; }
MSABI char ctypeSmall(const Ctype*, char c) { return small(c); }
MSABI char ctypeCapital(const Ctype*, char c) { return capital(c); }
MSABI const char* ctypeSmallAll(const Ctype*, char* from, const char* to) {
    for (; from != to; from++) *from = small(*from);
    return from;
}
MSABI const char* ctypeCapitalAll(const Ctype*, char* from, const char* to) {
    for (; from != to; from++) *from = capital(*from);
    return from;
}
MSABI char ctypeSame(const Ctype*, char c, char) { return c; }
MSABI const char* ctypeWidenAll(const Ctype*, const char* from, const char* to, char* out) {
    std::memcpy(out, from, to - from);
    return to;
}
MSABI const char* ctypeNarrowAll(const Ctype*, const char* from, const char* to, char, char* out) {
    std::memcpy(out, from, to - from);
    return to;
}
// Microsoft's compiler lists overloads in reverse order.
const Table<11> ctypeTable{.functions = {SOTR_FACET, address(ctypeSmallAll), address(ctypeSmall), address(ctypeCapitalAll), address(ctypeCapital),
                                         address(ctypeWidenAll), address(ctypeSame), address(ctypeNarrowAll), address(ctypeSame)}};

enum Conversion : int { converted, partial, failed, unchanged }; // codecvt_base::result
struct CvtInfo {                                                 // _Cvtvec
    uint32_t page = 0, longest = 1;
    int32_t classic = 1;
    uint8_t leadBytes[32]{};
};
struct WideCodecvt : Facet { // codecvt<wchar_t, char, mbstate_t>
    CvtInfo info;
};
static_assert(sizeof(WideCodecvt) == 64);
MSABI bool codecvtUnchanged(const Facet*) { return true; }
MSABI bool codecvtChanges(const Facet*) { return false; }
MSABI int codecvtOne(const Facet*) { return 1; } // The longest sequence, and the length of each.
template <class From, class To>
MSABI int codecvtSame(const Facet*, void*, From* from, From*, From** fromEnd, To* to, To*, To** toEnd) {
    *fromEnd = from;
    *toEnd = to;
    return unchanged;
}
template <class From, class To>
MSABI int codecvtCast(const Facet*, void*, const From* from, const From* fromEnd, const From** read, To* to, To* toEnd, To** written) {
    int result = converted;
    for (; from != fromEnd; from++, to++) {
        if (to == toEnd) result = partial;
        else if (std::make_unsigned_t<From>(*from) > 0xFF) result = failed; // The "C" locale has no such character.
        if (result != converted) break;
        *to = To(uint8_t(*from));
    }
    *read = from;
    *written = to;
    return result;
}
MSABI int codecvtUnshift(const Facet*, void*, char* to, char*, char** toEnd) {
    *toEnd = to;
    return unchanged;
}
MSABI int wideUnshift(const Facet*, void*, char* to, char*, char** toEnd) {
    *toEnd = to;
    return converted;
}
MSABI int codecvtLength(const Facet*, void*, const char* from, const char* to, size_t limit) {
    return int(std::min({size_t(to - from), limit, size_t(INT32_MAX)}));
}
const Table<10> codecvtTable{.functions = {SOTR_FACET, address(codecvtUnchanged), address(codecvtOne), address(codecvtOne),
                                           address(codecvtSame<const char, char>), address(codecvtSame<const char, char>),
                                           address(codecvtUnshift), address(codecvtLength)}};
const Table<10> wideCodecvtTable{.functions = {SOTR_FACET, address(codecvtChanges), address(codecvtOne), address(codecvtOne),
                                               address(codecvtCast<char, char16_t>), address(codecvtCast<char16_t, char>),
                                               address(wideUnshift), address(codecvtLength)}};
MSABI WideCodecvt* wideCodecvtConstruct(WideCodecvt* self, size_t references) {
    return new (self) WideCodecvt{{wideCodecvtTable.functions, uint32_t(references)}, {}};
}
SOTR_VIRTUAL(codecvt_always_noconv, 3)
SOTR_VIRTUAL(codecvt_in, 6)
SOTR_VIRTUAL(codecvt_out, 7)
SOTR_VIRTUAL(codecvt_unshift, 8)
SOTR_VIRTUAL(ctype_tolower_all, 3)
SOTR_VIRTUAL(ctype_tolower, 4)

constexpr size_t ctypeCategory = 2; // LC_CTYPE
Facet* makeCtype(uint32_t references) { return make<Ctype>(Facet{ctypeTable.functions, references}); }
Facet* makeCodecvt(uint32_t references) { return make<Facet>(codecvtTable.functions, references); }
MSABI size_t ctypeCategoryOf(Facet** out, const Locale*) {
    if (out && !*out) *out = makeCtype(0);
    return ctypeCategory;
}
MSABI size_t codecvtCategoryOf(Facet** out, const Locale*) {
    if (out && !*out) *out = makeCodecvt(0);
    return ctypeCategory;
}

// The one global locale. Other facets are not in there: use_facet in the DLLs then makes them by itself.
Locimp* globalLocale() {
    static Locimp* const classic = [] {
        auto shared = make<Locimp>(Facet{locimpTable.functions, 1}, nullptr, 0u, 0x3F, false); // All categories.
        yarnAssign(&shared->name, "C");
        addFacet(shared, makeCtype(0), idNumber(&ids.ctype));
        addFacet(shared, makeCodecvt(0), idNumber(&ids.codecvt));
        addFacet(shared, wideCodecvtConstruct(make<WideCodecvt>(), 0), idNumber(&ids.wideCodecvt));
        return shared;
    }();
    return classic;
}
MSABI Locimp* globalLocimp() { return globalLocale(); }
MSABI Locimp* initLocale(bool share) {
    if (share) retain(globalLocale());
    return globalLocale();
}
Locale* newLocale() { return make<Locale>(initLocale(true)); }
void deleteLocale(Locale* locale) {
    if (locale) release(locale->shared);
    std::free(locale);
}

struct Locinfo { // Holds the lock while it lives.
    int lock;
    Yarn days, months, wideDays, wideMonths, before, name;
};
static_assert(sizeof(Locinfo) == 104);
MSABI Locinfo* locinfoConstruct(Locinfo* self, const char* name) {
    lockitConstruct(&self->lock, 0);
    self->days = self->months = self->wideDays = self->wideMonths = self->before = self->name = {};
    yarnAssign(&self->name, name && (!*name || !std::strcmp(name, "C")) ? "C" : "*"); // "*": there is no such locale.
    return self;
}
MSABI void locinfoDestroy(Locinfo* self) {
    for (Yarn* text : {&self->days, &self->months, &self->wideDays, &self->wideMonths, &self->before, &self->name}) std::free(text->text);
    lockitDestroy(&self->lock);
}
struct CollateInfo { // _Collvec
    uint32_t page;
    void* localeName;
};
MSABI CollateInfo* locinfoCollate(const Locinfo*, CollateInfo* result) { return new (result) CollateInfo{}; }
MSABI CvtInfo* locinfoConvert(const Locinfo*, CvtInfo* result) { return new (result) CvtInfo{}; }
MSABI const char* locinfoFalse(const Locinfo*) { return "false"; }
MSABI const char* locinfoTrue(const Locinfo*) { return "true"; }
MSABI const char16_t* locinfoDays(const Locinfo*) {
    return u":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday";
}
MSABI const char16_t* locinfoMonths(const Locinfo*) {
    return u":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August:Sep:September"
           u":Oct:October:Nov:November:Dec:December";
}
MSABI int _Mbrtowc(char16_t* out, const char* text, size_t size, void*, const CvtInfo*) {
    if (!size) return 0;
    *out = uint8_t(*text);
    return *text != 0;
}
MSABI int _Strcoll(const char* a, const char* aEnd, const char* b, const char* bEnd, const CollateInfo*) {
    return std::string_view(a, aEnd).compare({b, bEnd});
}
MSABI size_t _Strxfrm(char* out, const char* outEnd, const char* text, const char* end, const CollateInfo*) {
    if (end - text <= outEnd - out) std::memcpy(out, text, end - text);
    return end - text;
}

// ---- basic_streambuf<char>
struct Streambuf {
    void* const* vtable;
    char *getFirst, *putFirst;
    char **atGetFirst, **atPutFirst; // Usually those two. A file's buffer points into its FILE instead.
    char *getNext, *putNext;
    char **atGetNext, **atPutNext;
    int32_t getCount, putCount;
    int32_t *atGetCount, *atPutCount;
    Locale* locale;

    char* get() const { return *atGetNext; }
    char* put() const { return *atPutNext; }
    int32_t readable() const { return get() ? *atGetCount : 0; }
    int32_t writable() const { return put() ? *atPutCount : 0; }
    void skipGet(int32_t n) { *atGetNext += n, *atGetCount -= n; }
    void skipPut(int32_t n) { *atPutNext += n, *atPutCount -= n; }
};
static_assert(sizeof(Streambuf) == 104);
enum BufferSlot {
    bufferDelete, bufferLock, bufferUnlock, bufferOverflow, bufferPutBack, bufferShowMany, bufferUnderflow, bufferUflow,
    bufferGet, bufferPut, bufferSeek, bufferSeekTo, bufferSet, bufferSync, bufferImbue, bufferSlots
};
struct Position { // fpos<mbstate_t>
    int64_t offset, file, state;
};
constexpr int endOfFile = -1;

MSABI void bufferInit(Streambuf* self) {
    self->atGetFirst = &self->getFirst, self->atPutFirst = &self->putFirst;
    self->atGetNext = &self->getNext, self->atPutNext = &self->putNext;
    self->atGetCount = &self->getCount, self->atPutCount = &self->putCount;
    self->getFirst = self->putFirst = self->getNext = self->putNext = nullptr;
    self->getCount = self->putCount = 0;
}
MSABI void bufferDestroy(Streambuf* self) { deleteLocale(std::exchange(self->locale, nullptr)); }
MSABI void* deleteBuffer(Streambuf* self, uint32_t mode) {
    bufferDestroy(self);
    if (mode & 1) std::free(self);
    return self;
}
MSABI void bufferNothing(Streambuf*) {}
MSABI int bufferEnd(Streambuf*, int) { return endOfFile; }
MSABI int bufferZero(Streambuf*) { return 0; }
MSABI int64_t bufferZero64(Streambuf*) { return 0; }
MSABI Position* bufferNowhere(Streambuf*, Position* result) {
    *result = {-1, 0, 0};
    return result;
}
MSABI Streambuf* bufferSelf(Streambuf* self, char*, int64_t) { return self; }
MSABI void bufferImbued(Streambuf*, const Locale*) {}

// These three call other virtual functions, which are the DLL's when it derives a class and can throw.
template <class F>
void orThrow(const Context* caller, F&& body) {
    ExceptionPointers caught;
    if (!attempt(body, caught)) rethrow(caller, caught);
}
int uflow(const Context* caller, Streambuf* self) {
    int next = endOfFile;
    orThrow(caller, [&] {
        if (callVirtual<int>(self, bufferUnderflow) == endOfFile) return;
        next = uint8_t(*self->get());
        self->skipGet(1);
    });
    return next;
}
SOTR_THROWS(uflow)
bool fastGet(uint64_t self, uint64_t to, uint64_t count, uint64_t* result) {
    auto& buffer = *reinterpret_cast<Streambuf*>(self);
    *result = 0;
    if (int64_t(count) <= 0) return true;
    if (buffer.readable() < int64_t(count)) return false;
    std::memcpy(reinterpret_cast<char*>(to), buffer.get(), count);
    buffer.skipGet(int32_t(count));
    *result = count;
    return true;
}
int64_t xsgetn(const Context* caller, Streambuf* self, char* to, int64_t count) {
    int64_t done = 0;
    orThrow(caller, [&] {
        while (done < count) {
            if (const int64_t part = std::min<int64_t>(self->readable(), count - done); part > 0) {
                std::memcpy(to + done, self->get(), part);
                self->skipGet(int32_t(part));
                done += part;
            } else {
                const int next = callVirtual<int>(self, bufferUflow);
                if (next == endOfFile) break;
                to[done++] = char(next);
            }
        }
    });
    return done;
}
SOTR_THROWS(xsgetn)
SOTR_FAST(xsgetn, fastGet)
bool fastPut(uint64_t self, uint64_t from, uint64_t count, uint64_t* result) {
    auto& buffer = *reinterpret_cast<Streambuf*>(self);
    *result = 0;
    if (int64_t(count) <= 0) return true;
    if (buffer.writable() < int64_t(count)) return false;
    std::memcpy(buffer.put(), reinterpret_cast<const char*>(from), count);
    buffer.skipPut(int32_t(count));
    *result = count;
    return true;
}
int64_t xsputn(const Context* caller, Streambuf* self, const char* from, int64_t count) {
    int64_t done = 0;
    orThrow(caller, [&] {
        while (done < count) {
            if (const int64_t part = std::min<int64_t>(self->writable(), count - done); part > 0) {
                std::memcpy(self->put(), from + done, part);
                self->skipPut(int32_t(part));
                done += part;
            } else {
                if (callVirtual<int>(self, bufferOverflow, int(uint8_t(from[done]))) == endOfFile) break;
                done++;
            }
        }
    });
    return done;
}
SOTR_THROWS(xsputn)
SOTR_FAST(xsputn, fastPut)

#define SOTR_BUFFER(del, over, puts, sync)                                                                                             \
    address(del), address(bufferNothing), address(bufferNothing), address(over), address(bufferEnd), address(bufferZero64),            \
        address(bufferEnd), address(sotr_uflow), address(sotr_quick_xsgetn), address(puts), address(bufferNowhere),               \
        address(bufferNowhere), address(bufferSelf), address(sync), address(bufferImbued)
const Table<bufferSlots> bufferTable{.functions = {SOTR_BUFFER(deleteBuffer, bufferEnd, sotr_quick_xsputn, bufferZero)}};
MSABI Streambuf* bufferConstruct(Streambuf* self) {
    self->vtable = bufferTable.functions;
    self->locale = newLocale();
    bufferInit(self);
    return self;
}
MSABI Locale* bufferLocale(const Streambuf* self, Locale* result) {
    retain(self->locale->shared);
    return new (result) Locale(*self->locale);
}
MSABI char* bufferEback(const Streambuf* self) { return *self->atGetFirst; }
MSABI char* bufferGptr(const Streambuf* self) { return self->get(); }
MSABI char* bufferEgptr(const Streambuf* self) { return self->get() + *self->atGetCount; }
MSABI char* bufferPbase(const Streambuf* self) { return *self->atPutFirst; }
MSABI char* bufferPptr(const Streambuf* self) { return self->put(); }
MSABI char* bufferPninc(Streambuf* self) {
    self->skipPut(1);
    return self->put() - 1;
}
SOTR_VIRTUAL(streambuf_sputn, 9)
bool fastSputc(uint64_t self, uint64_t character, uint64_t, uint64_t* result) {
    const char c = char(character);
    if (!fastPut(self, reinterpret_cast<uint64_t>(&c), 1, result)) return false;
    *result = uint8_t(c);
    return true;
}
} // namespace
// overflow() takes the character as a positive number.
extern "C" [[gnu::visibility("hidden")]] void sotr_sputc();
asm(R"(.pushsection .text
.globl sotr_sputc
.hidden sotr_sputc
.type sotr_sputc,@function
sotr_sputc:
    movzbl %dl,%edx
    mov (%rcx),%rax
    jmp *8*3(%rax)
.size sotr_sputc,.-sotr_sputc
.popsection)");
namespace {
SOTR_FAST(sputc, fastSputc)

// ---- ios_base and basic_ios<char>
struct Ostream;
struct IosWord { // iword() and pword()
    IosWord* next;
    int32_t index, number;
    void* pointer;
};
struct IosCallback {
    IosCallback* next;
    int32_t index;
    void MSABI (*function)(int event, struct Ios*, int index);
};
struct Ios {
    void* const* vtable;
    size_t standard; // Which of the standard streams it is: they are never destroyed.
    int32_t state, exceptions, flags;
    int64_t precision, width;
    IosWord* words;
    IosCallback* callbacks;
    Locale* locale;
    Streambuf* buffer;
    Ostream* tied;
    char fill;
};
static_assert(sizeof(Ios) == 96);
enum : int {
    atEnd = 1, failBit = 2, badBit = 4, stateBits = 0x17, // The state.
    skipSpace = 1, flushAlways = 2, upperCase = 4, showBase = 8, showPoint = 0x10, showPlus = 0x20, alignLeft = 0x40, alignRight = 0x80,
    alignInside = 0x100, decimal = 0x200, octal = 0x400, hexadecimal = 0x800, scientific = 0x1000, fixedPoint = 0x2000,
    align = alignLeft | alignRight | alignInside, base = decimal | octal | hexadecimal, floating = scientific | fixedPoint,
    forInput = 1, forOutput = 2, seekAtEnd = 4, append = 8, truncate = 0x10, binary = 0x20, mustExist = 0x40, mustBeNew = 0x80
};
MSABI void* deleteIos(Ios*, uint32_t);
const Table<1> iosTable{.functions = {address(deleteIos)}};
MSABI Ios* iosConstruct(Ios* self) { return new (self) Ios{.vtable = iosTable.functions}; }
MSABI void iosDestroy(Ios* self) {
    self->vtable = iosTable.functions;
    if (self->standard) return;
    for (auto c = self->callbacks; c; c = c->next) c->function(0, self, c->index); // erase_event
    while (auto word = self->words) self->words = word->next, std::free(word);
    while (auto callback = self->callbacks) self->callbacks = callback->next, std::free(callback);
    deleteLocale(std::exchange(self->locale, nullptr));
}
MSABI void* deleteIos(Ios* self, uint32_t mode) {
    iosDestroy(self);
    if (mode & 1) std::free(self);
    return self;
}
void initIos(Ios& ios, Streambuf* buffer) {
    ios = {.vtable = ios.vtable, .state = buffer ? 0 : badBit, .flags = skipSpace | decimal, .precision = 6,
           .locale = newLocale(), .buffer = buffer, .fill = ' '};
}
MSABI char iosWiden(const Ios*, char c) { return c; }

// The classes of error_category that system_error needs.
struct Text { // std::string
    union {
        char inside[16];
        char* outside;
    };
    size_t size, capacity;
};
Text* makeText(Text* text, const char* from) {
    text->size = std::strlen(from);
    text->capacity = std::max<size_t>(text->size, 15);
    char* to = text->capacity == 15 ? text->inside : text->outside = static_cast<char*>(std::malloc(text->size + 1));
    std::memcpy(to, from, text->size + 1);
    return text;
}
struct Category;
struct Code { // error_code and error_condition
    int32_t value;
    const Category* category;
};
struct Category {
    void* const* vtable;
    uint64_t number; // What tells categories apart. Every DLL has objects of its own.
};
const char* futureText(int code) {
    static const char* const texts[]{"broken promise", "future already retrieved", "promise already satisfied", "no state"};
    return code >= 1 && code <= 4 ? texts[code - 1] : nullptr;
}
MSABI const char* errorText(int code);
MSABI void* deleteCategory(Category* self, uint32_t) { return self; }
MSABI const char* genericName(const Category*) { return "generic"; }
MSABI const char* iostreamName(const Category*) { return "iostream"; }
MSABI const char* futureName(const Category*) { return "future"; }
MSABI Text* genericMessage(const Category*, Text* result, int code) { return makeText(result, errorText(code)); }
MSABI Text* iostreamMessage(const Category*, Text* result, int code) {
    return makeText(result, code == 1 ? "iostream stream error" : errorText(code));
}
MSABI Text* futureMessage(const Category*, Text* result, int code) {
    return makeText(result, futureText(code) ? futureText(code) : errorText(code));
}
MSABI Code* categoryCondition(const Category* self, Code* result, int code) { return new (result) Code{code, self}; }
MSABI bool categoryEqualCode(const Category* self, const Code* code, int condition) {
    return self->number == code->category->number && code->value == condition;
}
MSABI bool categoryEqual(const Category* self, int code, const Code* condition) {
    Code own;
    callVirtual<Code*>(const_cast<Category*>(self), 3, &own, code);
    return own.category->number == condition->category->number && own.value == condition->value;
}
#define SOTR_CATEGORY(name, message)                                                                       \
    {.functions = {address(deleteCategory), address(name), address(message), address(categoryCondition), \
                   address(categoryEqualCode), address(categoryEqual)}}
const Table<6> genericErrors SOTR_CATEGORY(genericName, genericMessage), iostreamErrors SOTR_CATEGORY(iostreamName, iostreamMessage),
    futureErrors SOTR_CATEGORY(futureName, futureMessage);
const Category futureCategory{futureErrors.functions, 1}, genericCategory{genericErrors.functions, 3}, iostreamCategory{iostreamErrors.functions, 5};

// What a stream's exceptions() mask wants thrown. Kept until everything is unlocked again.
struct Failure {
    int bits = 0;             // An ios_base::failure about these,
    ExceptionPointers caught; // or what the buffer threw.

    explicit operator bool() const { return bits || caught.stored; }
    void raise(const Context* caller) {
        if (caught.stored) rethrow(caller, caught);
        if (!bits) return;
        throwStd(caller, iosFailure, bits & badBit ? "ios_base::badbit set: iostream stream error"
                                     : bits & failBit ? "ios_base::failbit set: iostream stream error"
                                                      : "ios_base::eofbit set: iostream stream error", 1, &iostreamCategory);
    }
};
Failure setState(Ios& ios, int state) {
    ios.state = (state | (ios.buffer ? 0 : badBit)) & stateBits;
    return {ios.state & ios.exceptions, {}};
}
// Runs what may throw. As in Microsoft's streams, that sets the bad bit, and is thrown on if the mask has it.
template <class F>
Failure tryBuffer(Ios& ios, F&& body) {
    ExceptionPointers caught;
    if (attempt(body, caught)) return {};
    ios.state |= badBit;
    if (ios.exceptions & badBit) return {0, caught};
    forget(caught);
    return {};
}
bool fastState(Ios& ios, int state, uint64_t* result) {
    *result = 0;
    return !setState(ios, state);
}
bool fastClear(uint64_t self, uint64_t state, uint64_t, uint64_t* result) { return fastState(*reinterpret_cast<Ios*>(self), int(state), result); }
bool fastSetstate(uint64_t self, uint64_t state, uint64_t, uint64_t* result) {
    return fastState(*reinterpret_cast<Ios*>(self), reinterpret_cast<Ios*>(self)->state | int(state), result);
}
// The state is set already when the fast way leads here.
void clear(const Context* caller, Ios* self, int, bool again) {
    if (again) throwAgain(caller);
    Failure{self->state & self->exceptions, {}}.raise(caller);
}
SOTR_THROWS(clear)
SOTR_FAST(clear, fastClear)
void setstate(const Context* caller, Ios* self, int, bool again) { clear(caller, self, 0, again); }
SOTR_THROWS(setstate)
SOTR_FAST(setstate, fastSetstate)

// ---- basic_ostream, basic_istream and basic_iostream. Their basic_ios is a virtual base: classes of the DLLs
// place it elsewhere and tell by the table that the object starts with. In front of it lies how far it is from
// where the class itself would have put it ("vtordisp"), for calls of virtual functions during construction.
template <class Stream>
Ios& iosOf(Stream* stream) {
    return *at<Ios>(stream, stream->bases[1]);
}
struct Ostream {
    const int32_t* bases;
};
struct Istream {
    const int32_t* bases;
    int64_t count; // gcount()
};
constexpr int32_t ostreamBases[]{0, 16}, istreamBases[]{0, 24}, iostreamBases[]{0, 32}, iostreamOutputBases[]{0, 16};
constexpr int outputAt = 16; // The Ostream in an iostream.

template <class Stream>
void beginBases(Stream* self, void* const* table, int32_t place) { // What constructors and destructors do first.
    Ios& ios = iosOf(self);
    ios.vtable = table;
    *at<int32_t>(&ios, -4) = self->bases[1] - place;
}
template <int32_t Place, void (*End)(void*)>
MSABI void* deleteStream(Ios* ios, uint32_t mode) { // Only for objects that are exactly this class.
    End(ios);
    iosDestroy(ios);
    void* self = at(ios, -Place);
    if (mode & 1) std::free(self);
    return self;
}
// Destructors get the address where basic_ios would be, because that is where the virtual function comes from.
void endOstream(void* place);
void endIstream(void* place);
void endIostream(void* place);
const Table<1> ostreamTable{.functions = {address(deleteStream<16, endOstream>)}};
const Table<1> istreamTable{.functions = {address(deleteStream<24, endIstream>)}};
const Table<1> iostreamTable{.functions = {address(deleteStream<32, endIostream>)}};
void endOstream(void* place) { beginBases(at<Ostream>(place, -16), ostreamTable.functions, 16); }
void endIstream(void* place) { beginBases(at<Istream>(place, -24), istreamTable.functions, 24); }
void endIostream(void* place) {
    auto self = at<Istream>(place, -32);
    beginBases(self, iostreamTable.functions, 32);
    endOstream(at(self, outputAt + 16));
    endIstream(at(self, 24));
}
MSABI void ostreamDestroy(void* place) { endOstream(place); }
MSABI void istreamDestroy(void* place) { endIstream(place); }
MSABI void iostreamDestroy(void* place) { endIostream(place); }
// `whole`: the object is no part of a larger one, so the virtual base is ours to construct.
MSABI Ostream* ostreamConstruct(Ostream* self, Streambuf* buffer, bool, int whole) {
    if (whole) self->bases = ostreamBases, iosConstruct(&iosOf(self));
    beginBases(self, ostreamTable.functions, 16);
    initIos(iosOf(self), buffer);
    return self;
}
MSABI Istream* istreamConstruct(Istream* self, Streambuf* buffer, bool, int whole) {
    if (whole) self->bases = istreamBases, iosConstruct(&iosOf(self));
    beginBases(self, istreamTable.functions, 24);
    self->count = 0;
    initIos(iosOf(self), buffer);
    return self;
}
MSABI Istream* iostreamConstruct(Istream* self, Streambuf* buffer, int whole) {
    if (whole) {
        self->bases = iostreamBases;
        at<Ostream>(self, outputAt)->bases = iostreamOutputBases;
        iosConstruct(&iosOf(self));
    }
    istreamConstruct(self, buffer, false, 0);
    beginBases(self, iostreamTable.functions, 32);
    return self;
}

MSABI void osfx(Ostream* self) { // Never throws.
    Ios& ios = iosOf(self);
    if (ios.state || !(ios.flags & flushAlways)) return;
    ExceptionPointers caught;
    int result = 0;
    if (!attempt([&] { result = callVirtual<int>(ios.buffer, bufferSync); }, caught)) forget(caught);
    if (result == -1) setState(ios, ios.state | badBit);
}
Failure flushStream(Ostream* self);

// One output operation. body(buffer) says whether all went well; `strict`: a stream that is not good turns bad.
template <class F>
Failure output(Ostream* self, bool strict, F&& body) {
    Ios& ios = iosOf(self);
    if (ios.buffer) callVirtual(ios.buffer, bufferLock);
    Failure failure;
    if (!ios.state && ios.tied && ios.tied != self) failure = flushStream(ios.tied);
    if (!failure) {
        int add = 0;
        if (ios.state)
            add = strict ? badBit : 0;
        else
            failure = tryBuffer(ios, [&] { add = body(*ios.buffer) ? 0 : badBit; });
        if (!failure) failure = setState(ios, ios.state | add);
    }
    if (!failure && !uncaughtException()) osfx(self);
    if (ios.buffer) callVirtual(ios.buffer, bufferUnlock);
    return failure;
}
Failure flushStream(Ostream* self) {
    if (!iosOf(self).buffer) return {};
    return output(self, false, [](Streambuf& buffer) { return callVirtual<int>(&buffer, bufferSync) != -1; });
}
bool putText(Streambuf& buffer, const char* text, int64_t size) {
    return size <= 0 || callVirtual<int64_t>(&buffer, bufferPut, text, size) == size;
}
bool putFill(Streambuf& buffer, char fill, int64_t count) {
    char some[64];
    std::memset(some, fill, sizeof(some));
    for (; count > 0; count -= sizeof(some))
        if (!putText(buffer, some, std::min<int64_t>(count, sizeof(some)))) return false;
    return true;
}
// A number with its sign or "0x" up to `prefix`, filled up to the width.
bool putNumber(Ios& ios, Streambuf& buffer, std::string_view text, size_t prefix) {
    const int64_t fill = std::exchange(ios.width, 0) - int64_t(text.size());
    const int side = ios.flags & align;
    if (side != alignLeft && side != alignInside && !putFill(buffer, ios.fill, fill)) return false;
    if (!putText(buffer, text.data(), int64_t(prefix))) return false;
    if (side == alignInside && !putFill(buffer, ios.fill, fill)) return false;
    if (!putText(buffer, text.data() + prefix, int64_t(text.size() - prefix))) return false;
    return side != alignLeft || putFill(buffer, ios.fill, fill);
}
size_t prefixOf(std::string_view text, bool hex) {
    size_t prefix = !text.empty() && (text[0] == '+' || text[0] == '-');
    if (hex && text.size() >= prefix + 2 && text[prefix] == '0' && (text[prefix + 1] | 32) == 'x') prefix += 2;
    return prefix;
}
Ostream* insertInteger(const Context* caller, Ostream* self, uint64_t bits, bool negative) { // `bits` is the magnitude for decimals.
    Ios& ios = iosOf(self);
    output(self, false, [&](Streambuf& buffer) {
        const int radix = ios.flags & base;
        char digits[32], format[8], *f = format;
        *f++ = '%';
        if (ios.flags & showBase) *f++ = '#';
        *f++ = 'l';
        *f++ = radix == octal ? 'o' : radix != hexadecimal ? 'u' : ios.flags & upperCase ? 'X' : 'x';
        *f = 0;
        char* text = digits + 1;
        size_t size = size_t(std::snprintf(text, sizeof(digits) - 1, format, bits));
        if (negative) *--text = '-', size++;
        return putNumber(ios, buffer, {text, size}, prefixOf({text, size}, radix == hexadecimal));
    }).raise(caller);
    return self;
}
template <class T>
Ostream* insertSigned(const Context* caller, Ostream* self, T value) {
    Ios& ios = iosOf(self);
    const int radix = ios.flags & base;
    if (radix == octal || radix == hexadecimal) return insertInteger(caller, self, std::make_unsigned_t<T>(value), false);
    if (value < 0) return insertInteger(caller, self, uint64_t(0) - uint64_t(int64_t(value)), true);
    if (!(ios.flags & showPlus)) return insertInteger(caller, self, uint64_t(value), false);
    output(self, false, [&](Streambuf& buffer) {
        char text[32];
        const int size = std::snprintf(text, sizeof(text), "%+lld", static_cast<long long>(value));
        return putNumber(ios, buffer, {text, size_t(size)}, 1);
    }).raise(caller);
    return self;
}
Ostream* insertInt(const Context* caller, Ostream* self, int32_t value) { return insertSigned(caller, self, value); }
Ostream* insertInt64(const Context* caller, Ostream* self, int64_t value) { return insertSigned(caller, self, value); }
Ostream* insertUint(const Context* caller, Ostream* self, uint32_t value) { return insertInteger(caller, self, value, false); }
Ostream* insertUint64(const Context* caller, Ostream* self, uint64_t value) { return insertInteger(caller, self, value, false); }
SOTR_THROWS(insertInt)
SOTR_THROWS(insertInt64)
SOTR_THROWS(insertUint)
SOTR_THROWS(insertUint64)
Ostream* insertFloat(const Context* caller, Ostream* self, float value) {
    Ios& ios = iosOf(self);
    output(self, false, [&](Streambuf& buffer) {
        const int style = ios.flags & floating;
        const bool capitals = ios.flags & upperCase, hex = style == floating;
        char format[8], *f = format;
        *f++ = '%';
        if (ios.flags & showPlus) *f++ = '+';
        if (ios.flags & showPoint) *f++ = '#';
        *f++ = '.', *f++ = '*';
        *f++ = char((hex ? 'a' : style == fixedPoint ? 'f' : style == scientific ? 'e' : 'g') - (capitals ? 32 : 0));
        *f = 0;
        const int precision = hex ? -1 : int(ios.precision);
        std::string text(64, 0);
        static const locale_t plain = newlocale(LC_ALL_MASK, "C", nullptr); // Not the game's, which may want a decimal comma.
        const locale_t before = uselocale(plain);
        const int size = std::snprintf(text.data(), text.size() + 1, format, precision, double(value));
        text.resize(size_t(size));
        if (size > 64) std::snprintf(text.data(), text.size() + 1, format, precision, double(value));
        uselocale(before);
        return putNumber(ios, buffer, text, prefixOf(text, hex));
    }).raise(caller);
    return self;
}
SOTR_THROWS(insertFloat)
Ostream* insertPointer(const Context* caller, Ostream* self, uint64_t value) {
    output(self, false, [&](Streambuf& buffer) {
        char text[17];
        std::snprintf(text, sizeof(text), "%016lX", value);
        return putNumber(iosOf(self), buffer, {text, 16}, 0);
    }).raise(caller);
    return self;
}
SOTR_THROWS(insertPointer)
} // namespace
// out << endl: the function gets the stream and its result is ours, so a jump will do.
extern "C" [[gnu::visibility("hidden")]] void sotr_ostream_manipulator();
asm(".pushsection .text\n.globl sotr_ostream_manipulator\n.hidden sotr_ostream_manipulator\n"
    ".type sotr_ostream_manipulator,@function\nsotr_ostream_manipulator:\njmp *%rdx\n"
    ".size sotr_ostream_manipulator,.-sotr_ostream_manipulator\n.popsection");
namespace {
Ostream* insertIosManipulator(const Context* caller, Ostream* self, void* manipulator) {
    orThrow(caller, [&] { reinterpret_cast<Ios* MSABI (*)(Ios*)>(manipulator)(&iosOf(self)); });
    return self;
}
SOTR_THROWS(insertIosManipulator)
Ostream* put(const Context* caller, Ostream* self, char character) {
    output(self, true, [&](Streambuf& buffer) { return putText(buffer, &character, 1); }).raise(caller);
    return self;
}
SOTR_THROWS(put)
Ostream* write(const Context* caller, Ostream* self, const char* text, int64_t size) {
    output(self, true, [&](Streambuf& buffer) { return putText(buffer, text, size); }).raise(caller);
    return self;
}
SOTR_THROWS(write)
Ostream* flush(const Context* caller, Ostream* self) {
    flushStream(self).raise(caller);
    return self;
}
SOTR_THROWS(flush)

// One input operation without skipping spaces. body(buffer) answers with the state bits to add.
template <class F>
Failure input(Istream* self, bool evenAtEnd, F&& body) {
    Ios& ios = iosOf(self);
    Failure failure;
    if (evenAtEnd) failure = setState(ios, ios.state & ~atEnd);
    if (failure) return failure;
    Streambuf* const buffer = ios.buffer;
    if (buffer) callVirtual(buffer, bufferLock);
    if (ios.state)
        failure = setState(ios, ios.state | failBit);
    else {
        if (ios.tied) failure = flushStream(ios.tied);
        int add = 0;
        if (!failure && !ios.state) failure = tryBuffer(ios, [&] { add = body(*buffer); });
        if (!failure) failure = setState(ios, ios.state | add);
    }
    if (buffer) callVirtual(buffer, bufferUnlock);
    return failure;
}
Istream* read(const Context* caller, Istream* self, char* to, int64_t size) {
    self->count = 0;
    input(self, false, [&](Streambuf& buffer) {
        if (size > 0) self->count = callVirtual<int64_t>(&buffer, bufferGet, to, size);
        return size > 0 && self->count != size ? atEnd | failBit : 0;
    }).raise(caller);
    return self;
}
SOTR_THROWS(read)
Istream* seekg(const Context* caller, Istream* self, int64_t offset, int from) {
    input(self, true, [&](Streambuf& buffer) {
        Position now;
        callVirtual<Position*>(&buffer, bufferSeek, &now, offset, from, int(forInput));
        return now.offset + now.file == -1 ? int(failBit) : 0;
    }).raise(caller);
    return self;
}
SOTR_THROWS(seekg)
Position* tellg(const Context* caller, Istream* self, Position* result) {
    *result = {-1, 0, 0};
    input(self, false, [&](Streambuf& buffer) {
        Position now;
        *result = *callVirtual<Position*>(&buffer, bufferSeek, &now, int64_t(0), 1, int(forInput));
        return 0;
    }).raise(caller);
    return result;
}
SOTR_THROWS(tellg)

struct Manipulator { // _Smanip<__int64>
    void MSABI (*function)(Ios*, int64_t);
    int64_t value;
};
MSABI void applyPrecision(Ios* ios, int64_t precision) { ios->precision = precision; }
MSABI Manipulator* setprecision(Manipulator* result, int64_t precision) { return new (result) Manipulator{applyPrecision, precision}; }

// std::cerr writes to the game's standard error, unbuffered.
MSABI int64_t cerrPut(Streambuf*, const char* text, int64_t size) { return size > 0 ? int64_t(std::fwrite(text, 1, size_t(size), stderr)) : 0; }
MSABI int cerrOverflow(Streambuf*, int character) { return character == endOfFile ? 0 : std::fputc(character, stderr); }
const Table<bufferSlots> cerrTable{.functions = {SOTR_BUFFER(deleteBuffer, cerrOverflow, cerrPut, bufferZero)}};
Ostream* standardError() {
    static Ostream* const cerr = [] {
        alignas(8) static uint8_t memory[16 + sizeof(Ios)];
        static Streambuf buffer;
        bufferConstruct(&buffer)->vtable = cerrTable.functions;
        auto stream = ostreamConstruct(reinterpret_cast<Ostream*>(memory), &buffer, true, 1);
        iosOf(stream).standard = 1;
        iosOf(stream).flags |= flushAlways;
        return stream;
    }();
    return cerr;
}

void* openFile(const std::string& path, int mode) {
    struct {
        int mode;
        const char* text;
    } static constexpr modes[]{
        {forInput, "r"}, {forOutput, "w"}, {forOutput | truncate, "w"}, {forOutput | append, "a"}, {forInput | forOutput, "r+"},
        {forInput | forOutput | truncate, "w+"}, {forInput | forOutput | append, "a+"}, {forOutput | mustBeNew, "wx"},
        {forOutput | truncate | mustBeNew, "wx"}, {forInput | forOutput | truncate | mustBeNew, "w+x"},
    };
    const bool end = mode & seekAtEnd, bytes = mode & binary;
    if (mode & mustExist) mode |= forInput;
    if (mode & append) mode |= forOutput;
    mode &= ~(seekAtEnd | binary | mustExist);
    auto found = std::ranges::find(modes, mode, [](auto& m) { return m.mode; });
    if (found == std::end(modes)) return nullptr;
    void* file = openStream(path, (std::string(found->text) + (bytes ? "b" : "")).c_str());
    if (file && end && windows<int MSABI(void*, int64_t, int)>("_fseeki64")(file, 0, SEEK_END)) {
        windows<int MSABI(void*)>("fclose")(file);
        return nullptr;
    }
    return file;
}
MSABI bool uncaughtNow() { return uncaughtException(); }
MSABI void* fiopen(const char* path, int mode, int) { return openFile(path, mode); }
MSABI void* wideFiopen(const char16_t* path, int mode, int) { return openFile(narrow(path), mode); }

// ---- Errors
enum : int { // errno in Microsoft's numbers
    EPERM_ = 1, ENOENT_ = 2, ESRCH_ = 3, EINTR_ = 4, EIO_ = 5, EBADF_ = 9, EAGAIN_ = 11, ENOMEM_ = 12, EACCES_ = 13, EFAULT_ = 14,
    EBUSY_ = 16, EEXIST_ = 17, EXDEV_ = 18, ENODEV_ = 19, EINVAL_ = 22, EMFILE_ = 24, ENOSPC_ = 28, EPIPE_ = 32, EDEADLK_ = 36,
    ENAMETOOLONG_ = 38, ENOLCK_ = 39, ENOSYS_ = 40, ENOTEMPTY_ = 41, ECANCELED_ = 105, ENOTSUP_ = 129, ETIMEDOUT_ = 138
};
MSABI const char* errorText(int code) {
    static const char* const low[]{ // From 0. Null: not a POSIX error.
        "success", "operation not permitted", "no such file or directory", "no such process", "interrupted", "io error",
        "no such device or address", "argument list too long", "executable format error", "bad file descriptor", "no child process",
        "resource unavailable try again", "not enough memory", "permission denied", "bad address", nullptr, "device or resource busy",
        "file exists", "cross device link", "no such device", "not a directory", "is a directory", "invalid argument",
        "too many files open in system", "too many files open", "inappropriate io control operation", nullptr, "file too large",
        "no space on device", "invalid seek", "read only file system", "too many links", "broken pipe", "argument out of domain",
        "result out of range", nullptr, "resource deadlock would occur", nullptr, "filename too long", "no lock available",
        "function not supported", "directory not empty", "illegal byte sequence"};
    static const char* const high[]{ // From 100.
        "address in use", "address not available", "address family not supported", "connection already in progress", "bad message",
        "operation canceled", "connection aborted", "connection refused", "connection reset", "destination address required",
        "host unreachable", "identifier removed", "operation in progress", "already connected", "too many symbolic link levels",
        "message size", "network down", "network reset", "network unreachable", "no buffer space", "no message available", "no link",
        "no message", "no protocol option", "no stream resources", "not a stream", "not connected", "state not recoverable",
        "not a socket", "not supported", "operation not supported", nullptr, "value too large", "owner dead", "protocol error",
        "protocol not supported", "wrong protocol type", "stream timeout", "timed out", "text file busy", "operation would block"};
    const char* text = nullptr;
    if (code >= 0 && code < int(std::size(low))) text = low[code];
    if (code >= 100 && code < 100 + int(std::size(high))) text = high[code - 100];
    return text ? text : "unknown error";
}
MSABI int windowsError(int code) { // To errno, or 0.
    static constexpr struct {
        int16_t windows, posix;
    } table[]{
        {1, ENOSYS_}, {2, ENOENT_}, {3, ENOENT_}, {4, EMFILE_}, {5, EACCES_}, {6, EINVAL_}, {8, ENOMEM_}, {12, EACCES_}, {14, ENOMEM_},
        {15, ENODEV_}, {16, EACCES_}, {17, EXDEV_}, {19, EACCES_}, {20, ENODEV_}, {21, EAGAIN_}, {25, EIO_}, {29, EIO_}, {30, EIO_},
        {32, EACCES_}, {33, ENOLCK_}, {39, ENOSPC_}, {50, ENOTSUP_}, {53, ENOENT_}, {55, ENODEV_}, {67, ENOENT_}, {80, EEXIST_},
        {82, EACCES_}, {87, EINVAL_}, {109, EPIPE_}, {110, EIO_}, {111, ENAMETOOLONG_}, {112, ENOSPC_}, {121, ETIMEDOUT_}, {123, ENOENT_},
        {131, EINVAL_}, {142, EBUSY_}, {145, ENOTEMPTY_}, {170, EBUSY_}, {183, EEXIST_}, {206, ENAMETOOLONG_}, {212, ENOLCK_},
        {258, ETIMEDOUT_}, {267, EINVAL_}, {995, ECANCELED_}, {998, EACCES_}, {1011, EIO_}, {1012, EIO_}, {1013, EIO_}, {1237, EAGAIN_},
        {1460, ETIMEDOUT_}, {2401, EBUSY_}, {2404, EBUSY_}, {4392, EINVAL_},
        // Windows Sockets
        {10004, EINTR_}, {10009, EBADF_}, {10013, EACCES_}, {10014, EFAULT_}, {10022, EINVAL_}, {10024, EMFILE_}, {10035, 140}, {10036, 112},
        {10037, 103}, {10038, 128}, {10039, 109}, {10040, 115}, {10041, 136}, {10042, 123}, {10043, 135}, {10045, 130}, {10047, 102},
        {10048, 100}, {10049, 101}, {10050, 116}, {10051, 118}, {10052, 117}, {10053, 106}, {10054, 108}, {10055, 119}, {10056, 113},
        {10057, 126}, {10060, 138}, {10061, 107}, {10063, ENAMETOOLONG_}, {10065, 110}};
    auto found = std::ranges::lower_bound(table, code, {}, [](auto& e) { return int(e.windows); });
    return found != std::end(table) && found->windows == code ? found->posix : 0;
}

void Xbad_alloc(const Context* caller) { throwStd(caller, badAlloc, "bad allocation"); }
void Xbad_function_call(const Context* caller) { throwStd(caller, badFunctionCall, "bad function call"); }
void Xinvalid_argument(const Context* caller, const char* text) { throwStd(caller, invalidArgument, text); }
void Xlength_error(const Context* caller, const char* text) { throwStd(caller, lengthError, text); }
void Xout_of_range(const Context* caller, const char* text) { throwStd(caller, outOfRange, text); }
void Xregex_error(const Context* caller, int code) {
    static const char* const names[]{"collate", "ctype", "escape", "backref", "brack", "paren", "brace", "badbrace", "range", "space",
                                     "badrepeat", "complexity", "stack", "parse", "syntax"};
    char text[48] = "regex_error"; // No std::string: a throw does not come back to destroy it.
    if (code >= 0 && code < int(std::size(names))) std::snprintf(text, sizeof(text), "regex_error(error_%s)", names[code]);
    throwStd(caller, regexError, text, code);
}
SOTR_THROWS(Xbad_alloc)
SOTR_THROWS(Xbad_function_call)
SOTR_THROWS(Xinvalid_argument)
SOTR_THROWS(Xlength_error)
SOTR_THROWS(Xout_of_range)
SOTR_THROWS(Xregex_error)
void Throw_Cpp_error(const Context* caller, int which) { // The numbers of xthreads.h.
    static constexpr int codes[]{EBUSY_, EINVAL_, ESRCH_, ENOMEM_, EPERM_, EDEADLK_, EAGAIN_};
    const int code = codes[std::clamp(which, 0, 6)];
    char text[96];
    std::snprintf(text, sizeof(text), "%s: %s", errorText(code), errorText(code));
    throwStd(caller, systemError, text, code, &genericCategory);
}
void Throw_C_error(const Context* caller, int result) { // _Thrd_result
    if (result == 1 || result == 2) Throw_Cpp_error(caller, 6);
    if (result == 3) Throw_Cpp_error(caller, 0);
    if (result == 4) Throw_Cpp_error(caller, 1);
    escape("A thread function failed for no reason");
}
void Throw_future_error(const Context* caller, const Code* code) {
    throwStd(caller, futureError, futureText(code->value), code->value, &futureCategory);
}
void Rethrow_future_exception(const Context* caller, ExceptionPointers* pointer) { rethrow(caller, *pointer); }
SOTR_THROWS(Throw_Cpp_error)
SOTR_THROWS(Throw_C_error)
SOTR_THROWS(Throw_future_error)
SOTR_THROWS(Rethrow_future_exception)

// ---- PPL tasks, as Microsoft builds them for desktop programs: without contexts to return to.
struct Function { // std::function<void()>
    void* inside[7];
    void* target; // Points to `inside` for small ones. Slot 2 calls it, slot 4 destroys it.
};
void CallInContext(const Context* caller, const void*, Function* function, bool) { // The function is ours to destroy.
    if (!function->target) throwStd(caller, badFunctionCall, "bad function call");
    ExceptionPointers caught;
    const bool whole = attempt([&] { callVirtual(function->target, 2); }, caught);
    callVirtual(function->target, 4, function->target != function->inside); // Whether to free it as well.
    function->target = nullptr;
    if (!whole) rethrow(caller, caught);
}
SOTR_THROWS(CallInContext)
struct TaskContext { // task_continuation_context
    void* context;
    bool runInline;
};
MSABI TaskContext* taskContextConstruct(TaskContext* self) { return new (self) TaskContext{}; }
MSABI void taskNothing(void*) {}
MSABI void unobservedException() { escape("A task failed and nobody looked at its exception"); }
} // namespace

std::span<const Export> streamExports() {
#define SOTR_EXPORT(name, function) {name, address(function)}
#define IOS "?$basic_ios@DU?$char_traits@D@std@@@std@@"
#define BUFFER "?$basic_streambuf@DU?$char_traits@D@std@@@std@@"
#define OSTREAM "?$basic_ostream@DU?$char_traits@D@std@@@std@@"
#define ISTREAM "?$basic_istream@DU?$char_traits@D@std@@@std@@"
#define IOSTREAM "?$basic_iostream@DU?$char_traits@D@std@@@std@@"
#define FROM_BUFFER "QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@"
#define CODECVT "?$codecvt@DDU_Mbstatet@@@std@@"
#define WIDE_CODECVT "?$codecvt@_WDU_Mbstatet@@@std@@"
    static const auto table = [] {
        std::vector<Export> all{
            SOTR_EXPORT("??0" IOS "IEAA@XZ", iosConstruct),
            SOTR_EXPORT("??1" IOS "UEAA@XZ", iosDestroy),
            SOTR_EXPORT("?clear@" IOS "QEAAXH_N@Z", sotr_quick_clear),
            SOTR_EXPORT("?setstate@" IOS "QEAAXH_N@Z", sotr_quick_setstate),
            SOTR_EXPORT("?widen@" IOS "QEBADD@Z", iosWiden),

            SOTR_EXPORT("??0" BUFFER "IEAA@XZ", bufferConstruct),
            SOTR_EXPORT("??1" BUFFER "UEAA@XZ", bufferDestroy),
            SOTR_EXPORT("?_Init@" BUFFER "IEAAXXZ", bufferInit),
            SOTR_EXPORT("?_Lock@" BUFFER "UEAAXXZ", bufferNothing),
            SOTR_EXPORT("?_Unlock@" BUFFER "UEAAXXZ", bufferNothing),
            SOTR_EXPORT("?_Pninc@" BUFFER "IEAAPEADXZ", bufferPninc),
            SOTR_EXPORT("?eback@" BUFFER "IEBAPEADXZ", bufferEback),
            SOTR_EXPORT("?gptr@" BUFFER "IEBAPEADXZ", bufferGptr),
            SOTR_EXPORT("?egptr@" BUFFER "IEBAPEADXZ", bufferEgptr),
            SOTR_EXPORT("?pbase@" BUFFER "IEBAPEADXZ", bufferPbase),
            SOTR_EXPORT("?pptr@" BUFFER "IEBAPEADXZ", bufferPptr),
            SOTR_EXPORT("?getloc@" BUFFER "QEBA?AVlocale@2@XZ", bufferLocale),
            SOTR_EXPORT("?imbue@" BUFFER "MEAAXAEBVlocale@2@@Z", bufferImbued),
            SOTR_EXPORT("?setbuf@" BUFFER "MEAAPEAV12@PEAD_J@Z", bufferSelf),
            SOTR_EXPORT("?showmanyc@" BUFFER "MEAA_JXZ", bufferZero64),
            SOTR_EXPORT("?sync@" BUFFER "MEAAHXZ", bufferZero),
            SOTR_EXPORT("?uflow@" BUFFER "MEAAHXZ", sotr_uflow),
            SOTR_EXPORT("?xsgetn@" BUFFER "MEAA_JPEAD_J@Z", sotr_quick_xsgetn),
            SOTR_EXPORT("?xsputn@" BUFFER "MEAA_JPEBD_J@Z", sotr_quick_xsputn),
            SOTR_EXPORT("?sputc@" BUFFER "QEAAHD@Z", sotr_quick_sputc),
            SOTR_EXPORT("?sputn@" BUFFER "QEAA_JPEBD_J@Z", sotr_streambuf_sputn),

            SOTR_EXPORT("??0" OSTREAM FROM_BUFFER "_N@Z", ostreamConstruct),
            SOTR_EXPORT("??1" OSTREAM "UEAA@XZ", ostreamDestroy),
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@H@Z", sotr_insertInt),
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@I@Z", sotr_insertUint),
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@K@Z", sotr_insertUint), // unsigned long has 32 bits.
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@_J@Z", sotr_insertInt64),
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@_K@Z", sotr_insertUint64),
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@M@Z", sotr_insertFloat),
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@PEBX@Z", sotr_insertPointer),
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z", sotr_ostream_manipulator),
            SOTR_EXPORT("??6" OSTREAM "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z", sotr_insertIosManipulator),
            SOTR_EXPORT("?_Osfx@" OSTREAM "QEAAXXZ", osfx),
            SOTR_EXPORT("?flush@" OSTREAM "QEAAAEAV12@XZ", sotr_flush),
            SOTR_EXPORT("?put@" OSTREAM "QEAAAEAV12@D@Z", sotr_put),
            SOTR_EXPORT("?write@" OSTREAM "QEAAAEAV12@PEBD_J@Z", sotr_write),
            SOTR_EXPORT("??0" ISTREAM FROM_BUFFER "_N@Z", istreamConstruct),
            SOTR_EXPORT("??1" ISTREAM "UEAA@XZ", istreamDestroy),
            SOTR_EXPORT("?read@" ISTREAM "QEAAAEAV12@PEAD_J@Z", sotr_read),
            SOTR_EXPORT("?seekg@" ISTREAM "QEAAAEAV12@_JH@Z", sotr_seekg),
            SOTR_EXPORT("?tellg@" ISTREAM "QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", sotr_tellg),
            SOTR_EXPORT("??0" IOSTREAM FROM_BUFFER "@Z", iostreamConstruct),
            SOTR_EXPORT("??1" IOSTREAM "UEAA@XZ", iostreamDestroy),
            SOTR_EXPORT("?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z", setprecision),
            {"?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", standardError()},

            SOTR_EXPORT("??0_Lockit@std@@QEAA@H@Z", lockitConstruct),
            SOTR_EXPORT("??1_Lockit@std@@QEAA@XZ", lockitDestroy),
            SOTR_EXPORT("??0facet@locale@std@@IEAA@_K@Z", facetConstruct),
            SOTR_EXPORT("??1facet@locale@std@@MEAA@XZ", facetDestroy),
            SOTR_EXPORT("?_Incref@facet@locale@std@@UEAAXXZ", retainFacet),
            SOTR_EXPORT("?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ", releaseFacet),
            SOTR_EXPORT("??Bid@locale@std@@QEAA_KXZ", idNumber),
            SOTR_EXPORT("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", initLocale),
            SOTR_EXPORT("?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", globalLocimp),
            SOTR_EXPORT("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z", copyLocimp),
            SOTR_EXPORT("?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z", addFacet),
            SOTR_EXPORT("??0_Locinfo@std@@QEAA@PEBD@Z", locinfoConstruct),
            SOTR_EXPORT("??1_Locinfo@std@@QEAA@XZ", locinfoDestroy),
            SOTR_EXPORT("?_Getcoll@_Locinfo@std@@QEBA?AU_Collvec@@XZ", locinfoCollate),
            SOTR_EXPORT("?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ", locinfoConvert),
            SOTR_EXPORT("?_Getfalse@_Locinfo@std@@QEBAPEBDXZ", locinfoFalse),
            SOTR_EXPORT("?_Gettrue@_Locinfo@std@@QEBAPEBDXZ", locinfoTrue),
            SOTR_EXPORT("?_W_Getdays@_Locinfo@std@@QEBAPEBGXZ", locinfoDays),
            SOTR_EXPORT("?_W_Getmonths@_Locinfo@std@@QEBAPEBGXZ", locinfoMonths),
            SOTR_EXPORT("??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z", yarnAssign),
            SOTR_EXPORT("?c_str@?$_Yarn@D@std@@QEBAPEBDXZ", yarnText),
            {"?id@?$ctype@D@std@@2V0locale@2@A", &ids.ctype},
            {"?id@" CODECVT "2V0locale@2@A", &ids.codecvt},
            {"?id@" WIDE_CODECVT "2V0locale@2@A", &ids.wideCodecvt},
            {"?id@?$numpunct@D@std@@2V0locale@2@A", &ids.numpunct},
            {"?id@?$collate@D@std@@2V0locale@2@A", &ids.collate},
            SOTR_EXPORT("?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", ctypeCategoryOf),
            SOTR_EXPORT("?tolower@?$ctype@D@std@@QEBADD@Z", sotr_ctype_tolower),
            SOTR_EXPORT("?tolower@?$ctype@D@std@@QEBAPEBDPEADPEBD@Z", sotr_ctype_tolower_all),
            SOTR_EXPORT("?_Getcat@" CODECVT "SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", codecvtCategoryOf),
            SOTR_EXPORT("?always_noconv@codecvt_base@std@@QEBA_NXZ", sotr_codecvt_always_noconv),
            SOTR_EXPORT("?in@" CODECVT "QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", sotr_codecvt_in),
            SOTR_EXPORT("?out@" CODECVT "QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", sotr_codecvt_out),
            SOTR_EXPORT("?unshift@" CODECVT "QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", sotr_codecvt_unshift),
            SOTR_EXPORT("??0" WIDE_CODECVT "QEAA@_K@Z", wideCodecvtConstruct),
            SOTR_EXPORT("??1" WIDE_CODECVT "MEAA@XZ", facetDestroy),
            SOTR_EXPORT("?in@" WIDE_CODECVT "QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z", sotr_codecvt_in),
            SOTR_EXPORT("?out@" WIDE_CODECVT "QEBAHAEAU_Mbstatet@@PEB_W1AEAPEB_WPEAD3AEAPEAD@Z", sotr_codecvt_out),
            ENTRY(_Mbrtowc), ENTRY(_Strcoll), ENTRY(_Strxfrm),

            SOTR_EXPORT("?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z", fiopen),
            SOTR_EXPORT("?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z", wideFiopen),
            SOTR_EXPORT("?_Syserror_map@std@@YAPEBDH@Z", errorText),
            SOTR_EXPORT("?_Winerror_map@std@@YAHH@Z", windowsError),
            SOTR_EXPORT("?_Xbad_alloc@std@@YAXXZ", sotr_Xbad_alloc),
            SOTR_EXPORT("?_Xbad_function_call@std@@YAXXZ", sotr_Xbad_function_call),
            SOTR_EXPORT("?_Xinvalid_argument@std@@YAXPEBD@Z", sotr_Xinvalid_argument),
            SOTR_EXPORT("?_Xlength_error@std@@YAXPEBD@Z", sotr_Xlength_error),
            SOTR_EXPORT("?_Xout_of_range@std@@YAXPEBD@Z", sotr_Xout_of_range),
            SOTR_EXPORT("?_Xregex_error@std@@YAXW4error_type@regex_constants@1@@Z", sotr_Xregex_error),
            SOTR_EXPORT("?_Throw_C_error@std@@YAXH@Z", sotr_Throw_C_error),
            SOTR_EXPORT("?_Throw_Cpp_error@std@@YAXH@Z", sotr_Throw_Cpp_error),
            SOTR_EXPORT("?_Throw_future_error@std@@YAXAEBVerror_code@1@@Z", sotr_Throw_future_error),
            SOTR_EXPORT("?_Rethrow_future_exception@std@@YAXVexception_ptr@1@@Z", sotr_Rethrow_future_exception),
            SOTR_EXPORT("?uncaught_exception@std@@YA_NXZ", uncaughtNow),

            SOTR_EXPORT("??0task_continuation_context@Concurrency@@AEAA@XZ", taskContextConstruct),
            SOTR_EXPORT("?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z", sotr_CallInContext),
            SOTR_EXPORT("?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ", taskNothing),
            SOTR_EXPORT("?_Reset@_ContextCallback@details@Concurrency@@AEAAXXZ", taskNothing),
            SOTR_EXPORT("?ReportUnhandledError@_ExceptionHolder@details@Concurrency@@AEAAXXZ", taskNothing),
            SOTR_EXPORT("?_ReportUnobservedException@details@Concurrency@@YAXXZ", unobservedException),
        };
        // Traces for Microsoft's profiler.
        for (const char* name : {"?_LogCancelTask@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
                                 "?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z",
                                 "?_LogTaskCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
                                 "?_LogTaskExecutionCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
                                 "?_LogWorkItemCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
                                 "?_LogWorkItemStarted@_TaskEventLogger@details@Concurrency@@QEAAXXZ"})
            all.push_back(SOTR_EXPORT(name, taskNothing));
        const auto threads = threadExports();
        all.insert(all.end(), threads.begin(), threads.end());
        return all;
    }();
    return table;
}
} // namespace sotr::host
