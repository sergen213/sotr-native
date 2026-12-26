#include "win32.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <locale.h>

namespace sotr::host {
int crtError(int error) {
    switch (error) { // The first 34 are the same, apart from holes.
    case EDEADLK: return 36;
    case ENAMETOOLONG: return 38;
    case ENOSYS: return 40;
    case ENOTEMPTY: return 41;
    case EILSEQ: return 42;
    case EOVERFLOW: return 132;
    default: return error <= ERANGE ? error : EIO;
    }
}

namespace crt {
namespace {
// What a FILE* of the DLLs points to. Their basic_filebuf reads, writes and exchanges the three buffer fields through
// pointers. The count stays 0, so it comes to the functions below for every character it does not hold itself.
struct Stream {
    std::FILE* file;
    char* base = nullptr;
    char* next = nullptr;
    int32_t count = 0;
};

template <class T> T checked(T result, bool good) {
    if (!good) crtErrno() = crtError(errno);
    return result;
}

MSABI Stream* __acrt_iob_func(uint32_t index) {
    static Stream standard[]{{stdin}, {stdout}, {stderr}};
    return index < 3 ? &standard[index] : nullptr;
}
MSABI Stream* fopen(const char* path, const char* mode) { return static_cast<Stream*>(openStream(path, mode)); }
MSABI int32_t fclose(Stream* stream) {
    const int result = std::fclose(stream->file);
    delete stream;
    return checked(result, !result);
}
MSABI int32_t fflush(Stream* stream) {
    const int result = std::fflush(stream ? stream->file : nullptr);
    return checked(result, !result);
}
MSABI size_t fread(void* to, size_t size, size_t count, Stream* stream) {
    const auto got = std::fread(to, size, count, stream->file);
    return checked(got, got == count || std::feof(stream->file));
}
MSABI size_t fwrite(const void* from, size_t size, size_t count, Stream* stream) {
    const auto put = std::fwrite(from, size, count, stream->file);
    return checked(put, put == count);
}
MSABI int32_t fgetc(Stream* stream) { return std::fgetc(stream->file); }
MSABI int32_t fputc(int32_t c, Stream* stream) { return std::fputc(c, stream->file); }
MSABI int32_t ungetc(int32_t c, Stream* stream) { return std::ungetc(c, stream->file); }
MSABI int32_t _fseeki64(Stream* stream, int64_t offset, int32_t from) {
    const int result = fseeko(stream->file, offset, from);
    return checked(result, !result);
}
MSABI int32_t fgetpos(Stream* stream, int64_t* position) {
    *position = ftello(stream->file);
    return checked(*position < 0 ? -1 : 0, *position >= 0);
}
MSABI int32_t fsetpos(Stream* stream, const int64_t* position) { return _fseeki64(stream, *position, SEEK_SET); }
MSABI int32_t setvbuf(Stream* stream, char* buffer, int32_t mode, size_t size) {
    const int result = std::setvbuf(stream->file, buffer, mode == 4 ? _IONBF : mode == 0x40 ? _IOLBF : _IOFBF, size);
    return checked(result, !result);
}
MSABI void _lock_file(Stream* stream) { flockfile(stream->file); }
MSABI void _unlock_file(Stream* stream) { funlockfile(stream->file); }
MSABI int32_t _get_stream_buffer_pointers(Stream* stream, char*** base, char*** next, int32_t** count) {
    if (base) *base = &stream->base;
    if (next) *next = &stream->next;
    if (count) *count = &stream->count;
    return 0;
}

// ---- printf. Microsoft's va_list is an array of 8-byte slots.
enum Options : uint64_t { oldVsnprintf = 1, standardSnprintf = 2, wideByDefault = 4 };

template <class Char> struct Printer {
    std::basic_string<Char> out;
    const uint64_t* slots;
    uint64_t options;

    template <class T> T next() {
        T value;
        std::memcpy(&value, slots++, sizeof value);
        return value;
    }
    void pad(size_t length, int width, char with = ' ') {
        if (width > 0 && size_t(width) > length) out.append(width - length, Char(with));
    }
    void put(std::string_view ascii) { out.append(ascii.begin(), ascii.end()); }

    // At most `precision` characters of the output go out. The source need not end before that.
    template <class From> void text(const From* from, bool left, bool zeros, int width, int precision, size_t length = ~size_t(0)) {
        static constexpr From none[]{'(', 'n', 'u', 'l', 'l', ')', 0};
        if (!from) from = none;
        const size_t limit = precision < 0 ? ~size_t(0) : size_t(precision);
        if (length == ~size_t(0))
            for (length = 0; length < limit && from[length];) ++length;
        std::basic_string<Char> converted;
        std::basic_string_view<Char> shown;
        if constexpr (std::is_same_v<From, Char>) shown = {from, length};
        else {
            if constexpr (sizeof(Char) == 1) converted = narrow(std::u16string_view(from, length));
            else converted = widen({from, length});
            shown = converted;
            if (shown.size() > limit) {
                size_t cut = limit;
                if constexpr (sizeof(Char) == 1) // Not through the middle of a character.
                    while (cut && (shown[cut] & 0xc0) == 0x80) --cut;
                shown = shown.substr(0, cut);
            }
        }
        if (!left) pad(shown.size(), width, zeros ? '0' : ' ');
        out.append(shown);
        if (left) pad(shown.size(), width);
    }

    // False for a format that Microsoft's runtime rejects.
    bool print(const Char* format) {
        for (;;) {
            auto percent = format;
            while (*percent && *percent != '%') ++percent;
            out.append(format, percent);
            if (!*percent) return true;
            format = percent + 1;
            if (*format == '%') {
                out += *format++;
                continue;
            }
            std::string flags = "%";
            for (; *format == '-' || *format == '+' || *format == ' ' || *format == '#' || *format == '0'; ++format) flags += char(*format);
            bool left = flags.find('-') != flags.npos;
            auto number = [&] {
                if (*format == '*') return ++format, int(next<int32_t>());
                int value = 0;
                for (; *format >= '0' && *format <= '9'; ++format) value = std::min(value * 10 + (*format - '0'), 100'000'000);
                return value;
            };
            int width = number(), precision = -1;
            if (width < 0) left = true, flags += '-', width = -std::max(width, -100'000'000);
            if (*format == '.') ++format, precision = std::max(number(), -1);
            int bytes = 4;
            bool wide = false, thin = false;
            for (;; ++format) {
                if (*format == 'h') bytes = bytes == 2 ? 1 : 2, thin = true;
                else if (*format == 'l') bytes = format[1] == 'l' ? ++format, 8 : bytes, wide = true; // A Windows long has 4 bytes.
                else if (*format == 'w') wide = true;
                else if (*format == 'j' || *format == 'z' || *format == 't') bytes = 8;
                else if (*format == 'I') {
                    if (format[1] == '3' && format[2] == '2') format += 2;
                    else {
                        bytes = 8;
                        if (format[1] == '6' && format[2] == '4') format += 2;
                    }
                } else if (*format != 'L') break;
            }
            const char kind = *format < 0x80 ? char(*format) : 0;
            ++format;
            auto native = [&](const char* type, auto value) { // Linux' printf does the rest.
                const auto plain = flags + "*.*" + type;
                char small[128];
                const int length = std::snprintf(small, sizeof small, plain.c_str(), width, precision, value);
                if (length < int(sizeof small)) return put({small, size_t(length)});
                std::string large(length + 1, 0);
                std::snprintf(large.data(), large.size(), plain.c_str(), width, precision, value);
                put({large.data(), size_t(length)});
            };
            switch (kind) {
            case 'd': case 'i': {
                const auto value = next<int64_t>();
                native("ld", long(bytes == 8 ? value : bytes == 4 ? int32_t(value) : bytes == 2 ? int16_t(value) : int8_t(value)));
                break;
            }
            case 'u': case 'o': case 'x': case 'X': {
                const auto value = next<uint64_t>();
                const char type[]{'l', kind, 0};
                native(type, (unsigned long)(bytes == 8 ? value : bytes == 4 ? uint32_t(value) : bytes == 2 ? uint16_t(value) : uint8_t(value)));
                break;
            }
            case 'p': {
                precision = 16;
                std::erase(flags, '#');
                native("lX", next<unsigned long>());
                break;
            }
            case 'a': case 'A': case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': {
                const char type[]{kind, 0};
                native(type, next<double>()); // A long double is one too.
                break;
            }
            case 'c': case 'C': case 's': case 'S': case 'Z': {
                if (kind == 'Z') return false; // Counted strings of the Windows kernel.
                bool wideText = sizeof(Char) == 2 && options & wideByDefault;
                if (kind < 'a') wideText = !wideText; // Capitals mean the other kind.
                if (wide) wideText = true;
                if (thin) wideText = false;
                const bool zeros = !left && flags.find('0') != flags.npos;
                if (kind == 's' || kind == 'S') {
                    if (wideText) text(next<const char16_t*>(), left, zeros, width, precision);
                    else text(next<const char*>(), left, zeros, width, precision);
                } else if (wideText) {
                    const auto c = char16_t(next<uint64_t>());
                    text(&c, left, zeros, width, -1, 1);
                } else {
                    const auto c = char(next<uint64_t>());
                    text(&c, left, zeros, width, -1, 1);
                }
                break;
            }
            default: return false; // Also %n, which is switched off by default.
            }
        }
    }
};

// The DLLs never set a locale, whatever the game does with its own.
struct PlainLocale {
    locale_t before;
    PlainLocale() {
        static const locale_t plain = newlocale(LC_ALL_MASK, "C", nullptr);
        before = uselocale(plain);
    }
    ~PlainLocale() { uselocale(before); }
};

template <class Char> bool print(std::basic_string<Char>& out, uint64_t options, const Char* format, const uint64_t* slots) {
    PlainLocale locale;
    Printer<Char> printer{{}, slots, options};
    if (!format || !printer.print(format)) return crtErrno() = EINVAL, false;
    out = std::move(printer.out);
    return true;
}
template <class Char> int32_t printTo(uint64_t options, Char* to, size_t space, const Char* format, const uint64_t* slots) {
    std::basic_string<Char> text;
    if (!print(text, options, format, slots)) {
        if (to && space) *to = 0;
        return -1;
    }
    if (!to) return int32_t(text.size());
    const size_t length = std::min(text.size(), space);
    std::copy_n(text.data(), length, to);
    if (length < space) to[length] = 0;
    else if (space && !(options & oldVsnprintf)) to[space - 1] = 0;
    const bool whole = options & (oldVsnprintf | standardSnprintf) ? text.size() <= space : text.size() < space;
    return whole || options & standardSnprintf ? int32_t(text.size()) : -1;
}
MSABI int32_t __stdio_common_vsprintf(uint64_t options, char* to, size_t space, const char* format, void*, const uint64_t* slots) {
    return printTo(options, to, space, format, slots);
}
MSABI int32_t __stdio_common_vswprintf(uint64_t options, char16_t* to, size_t space, const char16_t* format, void*, const uint64_t* slots) {
    return printTo(options, to, space, format, slots);
}
MSABI int32_t __stdio_common_vsprintf_s(uint64_t options, char* to, size_t space, const char* format, void*, const uint64_t* slots) {
    if (!to || !space) return crtErrno() = EINVAL, -1;
    std::string text;
    *to = 0;
    if (!print(text, options, format, slots)) return -1;
    if (text.size() >= space) return crtErrno() = ERANGE, -1;
    std::memcpy(to, text.c_str(), text.size() + 1);
    return int32_t(text.size());
}
MSABI int32_t __stdio_common_vfprintf(uint64_t options, Stream* stream, const char* format, void*, const uint64_t* slots) {
    std::string text;
    if (!print(text, options, format, slots)) return -1;
    return std::fwrite(text.data(), 1, text.size(), stream->file) == text.size() ? int32_t(text.size()) : checked(-1, false);
}

const Export table[] = {
    ENTRY(__acrt_iob_func), ENTRY(__stdio_common_vfprintf), ENTRY(__stdio_common_vsprintf), ENTRY(__stdio_common_vsprintf_s),
    ENTRY(__stdio_common_vswprintf), ENTRY(_fseeki64), ENTRY(_get_stream_buffer_pointers), ENTRY(_lock_file), ENTRY(_unlock_file),
    ENTRY(fclose), ENTRY(fflush), ENTRY(fgetc), ENTRY(fgetpos), ENTRY(fopen), ENTRY(fputc), ENTRY(fread), ENTRY(fsetpos), ENTRY(fwrite),
    ENTRY(setvbuf), ENTRY(ungetc),
};
} // namespace
} // namespace crt

void* openStream(const std::string& path, const char* mode) {
    std::string plain; // Microsoft's further letters say how to cache, share and encode.
    for (auto c = mode; *c && *c != ','; ++c)
        if (std::strchr("rwa+x", *c)) plain += *c;
    auto file = std::fopen(linuxPath(path).c_str(), (plain + "e").c_str());
    if (file) return new crt::Stream{file};
    trace("fopen(%s, %s) failed with %d", path.c_str(), mode, errno);
    crtErrno() = crtError(errno);
    return nullptr;
}
std::span<const Export> stdioExports() { return crt::table; }
} // namespace sotr::host
