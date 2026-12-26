#include "win32.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fnmatch.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

// Files and folders, as far as the DLLs' std::filesystem and file streams ask kernel32 about them.
namespace sotr::host {
namespace {
constexpr size_t maxPath = 260;
using FileStatus = struct statx;

uint32_t windowsError(int error) {
    switch (error) {
    case ENOENT: return errorFileNotFound;
    case ENOTDIR: return errorPathNotFound;
    case EMFILE: case ENFILE: return errorTooManyFiles;
    case EACCES: case EPERM: case EISDIR: return errorAccessDenied;
    case EBADF: return errorInvalidHandle;
    case ENOMEM: return errorNotEnoughMemory;
    case EXDEV: return 17;       // ERROR_NOT_SAME_DEVICE
    case EROFS: return 19;       // ERROR_WRITE_PROTECT
    case EBUSY: return 32;       // ERROR_SHARING_VIOLATION
    case ENOSPC: return 112;     // ERROR_DISK_FULL
    case EEXIST: return errorAlreadyExists;
    case ENOTEMPTY: return 145;  // ERROR_DIR_NOT_EMPTY
    case ENAMETOOLONG: return 206; // ERROR_FILENAME_EXCED_RANGE
    case ELOOP: return 1921;     // ERROR_CANT_RESOLVE_FILENAME
    case EINVAL: return errorInvalidParameter;
    default: return errorGenFailure;
    }
}
// 1 when `done`, otherwise 0 with the last error from errno.
int32_t outcome(bool done, std::string_view about = "", const char* function = __builtin_FUNCTION()) {
    return done ? 1 : failed(windowsError(errno), 0, about, function);
}
std::string pathOf(const char16_t* path) { return linuxPath(narrow(path)); }

// Copies with the terminator. The length without it, or with it when the space is too small.
uint32_t giveText(const std::u16string& text, char16_t* out, uint32_t space) {
    if (text.size() >= space) return uint32_t(text.size() + 1);
    std::memcpy(out, text.c_str(), (text.size() + 1) * 2);
    return uint32_t(text.size());
}

// ---- What a file is
using FileTime = uint32_t[2]; // 100 ns since 1601, low half first.
constexpr int64_t since1601 = 116444736000000000;
void giveTime(void* out, const statx_timestamp& time) {
    const int64_t value = time.tv_sec * 10'000'000ll + time.tv_nsec / 100 + since1601;
    std::memcpy(out, &value, 8);
}
timespec takeTime(const void* time) { // Null, 0 and -1 leave it as it is.
    int64_t value = 0;
    if (time) std::memcpy(&value, time, 8);
    if (value <= 0) return {0, UTIME_OMIT};
    value -= since1601;
    const int64_t rest = (value % 10'000'000 + 10'000'000) % 10'000'000;
    return {(value - rest) / 10'000'000, rest * 100};
}

struct About : FileStatus {
    bool found;
    // Like Windows, does not follow a link unless told to.
    explicit About(int directory, const char* path, int flags = AT_SYMLINK_NOFOLLOW) {
        found = !::statx(directory, path, flags, STATX_BASIC_STATS | STATX_BTIME, this);
        if (found && !(stx_mask & STATX_BTIME)) stx_btime = std::min(stx_mtime, stx_ctime, [](auto& a, auto& b) { return a.tv_sec < b.tv_sec; });
    }
    explicit About(int descriptor) : About(descriptor, "", AT_EMPTY_PATH) {}
    bool link() const { return S_ISLNK(stx_mode); }
    bool folder() const { return S_ISDIR(stx_mode); }
    uint32_t attributes() const {
        const uint32_t some = (folder() ? 0x10 : 0) | (link() ? 0x400 : 0) | (stx_mode & S_IWUSR ? 0 : 1);
        return some ? some : 0x80; // FILE_ATTRIBUTE_NORMAL
    }
    uint32_t reparseTag() const { return link() ? 0xa000000c : 0; } // IO_REPARSE_TAG_SYMLINK
    uint64_t volume() const { return makedev(stx_dev_major, stx_dev_minor); }
    uint32_t sizeHigh() const { return uint32_t(stx_size >> 32); }
    uint32_t sizeLow() const { return uint32_t(stx_size); }
};

MSABI uint32_t GetFileAttributesW(const char16_t* path) {
    const auto name = pathOf(path);
    About about(AT_FDCWD, name.c_str());
    return about.found ? about.attributes() : failed(windowsError(errno), ~0u, name);
}
struct FileAttributes {
    uint32_t attributes;
    FileTime created, accessed, written;
    uint32_t sizeHigh, sizeLow;
};
static_assert(sizeof(FileAttributes) == 36);
void give(FileAttributes& out, const About& about) {
    out.attributes = about.attributes();
    giveTime(out.created, about.stx_btime), giveTime(out.accessed, about.stx_atime), giveTime(out.written, about.stx_mtime);
    out.sizeHigh = about.sizeHigh(), out.sizeLow = about.sizeLow();
}
MSABI int32_t GetFileAttributesExW(const char16_t* path, uint32_t level, FileAttributes* out) {
    const auto name = pathOf(path);
    if (level) return failed(errorInvalidParameter, 0, name);
    About about(AT_FDCWD, name.c_str());
    if (about.found) give(*out, about);
    return outcome(about.found, name);
}
bool setReadOnly(const std::string& path, bool readOnly) {
    struct stat now;
    if (stat(path.c_str(), &now)) return false;
    const auto mode = readOnly ? now.st_mode & ~0222 : now.st_mode | S_IWUSR;
    return mode == now.st_mode || !chmod(path.c_str(), mode & 07777);
}
MSABI int32_t SetFileAttributesW(const char16_t* path, uint32_t attributes) {
    const auto name = pathOf(path);
    return outcome(setReadOnly(name, attributes & 1), name);
}

// ---- Open files
void* const invalidHandle = reinterpret_cast<void*>(intptr_t(-1));
MSABI void* CreateFileW(const char16_t* path, uint32_t access, uint32_t, void*, uint32_t disposition, uint32_t flags, void*) {
    const auto name = pathOf(path);
    const bool write = access & 0x50000006, read = access & 0x90000001; // GENERIC_ or FILE_ bits.
    int mode = O_CLOEXEC | (write ? read ? O_RDWR : O_WRONLY : O_RDONLY);
    if (flags & 0x200000) mode |= O_NOFOLLOW; // FILE_FLAG_OPEN_REPARSE_POINT
    if (!read && !write) mode = (mode & ~O_ACCMODE) | O_PATH; // Only asks about the file, which needs no permission.
    About before(AT_FDCWD, name.c_str(), 0);
    switch (disposition) {
    case 1: mode |= O_CREAT | O_EXCL; break;
    case 2: mode |= O_CREAT | O_TRUNC; break;
    case 3: break;
    case 4: mode |= O_CREAT; break;
    case 5: mode |= O_TRUNC; break;
    default: return failed(errorInvalidParameter, invalidHandle, name);
    }
    if (mode & (O_CREAT | O_TRUNC) && mode & O_PATH) mode &= ~O_PATH; // O_PATH ignores these.
    if (before.found && before.folder() && !(flags & 0x2000000)) return failed(errorAccessDenied, invalidHandle, name); // FILE_FLAG_BACKUP_SEMANTICS
    const int file = open(name.c_str(), mode, 0666);
    if (file < 0) return failed(errno == EEXIST ? uint32_t(errorFileExists) : windowsError(errno), invalidHandle, name);
    auto handle = addHandle(file, {.kind = Handle::file, .path = std::filesystem::absolute(name).string(), .temporary = !!(flags & 0x4000000)});
    lastError() = before.found && (disposition == 2 || disposition == 4) ? uint32_t(errorAlreadyExists) : 0;
    return handle;
}
int fileOf(void* handle, Handle* out = nullptr) {
    Handle found;
    const int file = descriptorOf(handle, &found);
    if (file >= 0 && found.kind != Handle::file) return failed(errorInvalidHandle, -1);
    if (out) *out = std::move(found);
    return file;
}
struct FileInformation {
    uint32_t attributes;
    FileTime created, accessed, written;
    uint32_t volume, sizeHigh, sizeLow, links, indexHigh, indexLow;
};
static_assert(sizeof(FileInformation) == 52);
MSABI int32_t GetFileInformationByHandle(void* handle, FileInformation* out) {
    const int file = fileOf(handle);
    if (file < 0) return 0;
    About about(file);
    if (!about.found) return outcome(false);
    FileAttributes basic;
    give(basic, about);
    std::memcpy(out, &basic, 28); // The attributes and times are laid out alike.
    out->volume = uint32_t(about.volume()), out->sizeHigh = about.sizeHigh(), out->sizeLow = about.sizeLow(), out->links = about.stx_nlink;
    out->indexHigh = uint32_t(about.stx_ino >> 32), out->indexLow = uint32_t(about.stx_ino);
    return 1;
}
enum FileClass { basicInformation = 0, standardInformation = 1, dispositionInformation = 4, endInformation = 6, tagInformation = 9, idInformation = 18, dispositionInformationEx = 21 };
struct BasicInformation {
    uint64_t created, accessed, written, changed;
    uint32_t attributes, padding;
};
MSABI int32_t GetFileInformationByHandleEx(void* handle, uint32_t kind, void* out, uint32_t space) {
    const int file = fileOf(handle);
    if (file < 0) return 0;
    About about(file);
    if (!about.found) return outcome(false);
    auto answer = [&](const auto& value) {
        if (space < sizeof value) return failed(24, 0, "", "GetFileInformationByHandleEx"); // ERROR_BAD_LENGTH
        std::memcpy(out, &value, sizeof value);
        return 1;
    };
    switch (kind) {
    case basicInformation: {
        BasicInformation value{};
        giveTime(&value.created, about.stx_btime), giveTime(&value.accessed, about.stx_atime), giveTime(&value.written, about.stx_mtime),
            giveTime(&value.changed, about.stx_ctime);
        value.attributes = about.attributes();
        return answer(value);
    }
    case standardInformation: {
        struct {
            uint64_t allocated, size;
            uint32_t links;
            uint8_t deleting, folder, padding[2];
        } value{about.stx_blocks * 512, about.stx_size, about.stx_nlink, 0, about.folder(), {}};
        return answer(value);
    }
    case tagInformation: {
        const uint32_t value[]{about.attributes(), about.reparseTag()};
        return answer(value);
    }
    case idInformation: {
        const uint64_t value[]{about.volume(), about.stx_ino, 0};
        return answer(value);
    }
    default: return failed(errorInvalidParameter, 0);
    }
}
bool setTimes(const Handle& file, const void* accessed, const void* written) {
    const timespec times[]{takeTime(accessed), takeTime(written)};
    return !utimensat(AT_FDCWD, file.path.c_str(), times, 0);
}
MSABI int32_t SetFileInformationByHandle(void* handle, uint32_t kind, const void* in, uint32_t size) {
    Handle file;
    const int descriptor = fileOf(handle, &file);
    if (descriptor < 0) return 0;
    uint32_t flags = 0;
    switch (kind) {
    case basicInformation: {
        BasicInformation value;
        if (size < sizeof value) break;
        std::memcpy(&value, in, sizeof value);
        return outcome(setTimes(file, &value.accessed, &value.written) && (!value.attributes || setReadOnly(file.path, value.attributes & 1)), file.path);
    }
    case dispositionInformation:
        if (!size) break;
        // Windows deletes when the last handle closes. Linux may do it now, and open handles stay usable.
        return outcome(!*static_cast<const uint8_t*>(in) || !std::remove(file.path.c_str()), file.path);
    case dispositionInformationEx:
        if (size < 4) break;
        std::memcpy(&flags, in, 4);
        return outcome(!(flags & 1) || !std::remove(file.path.c_str()), file.path);
    case endInformation: {
        int64_t end;
        if (size < 8) break;
        std::memcpy(&end, in, 8);
        return outcome(!ftruncate(descriptor, end), file.path);
    }
    }
    return failed(errorInvalidParameter, 0, file.path);
}
MSABI int32_t SetFileTime(void* handle, const void*, const void* accessed, const void* written) {
    Handle file;
    return fileOf(handle, &file) < 0 ? 0 : outcome(setTimes(file, accessed, written), file.path);
}
MSABI int32_t SetFilePointerEx(void* handle, int64_t distance, int64_t* now, uint32_t from) {
    const int file = fileOf(handle);
    if (file < 0) return 0;
    if (from > 2) return failed(errorInvalidParameter, 0);
    const auto position = lseek(file, distance, int(from)); // The three ways have the same numbers.
    if (position >= 0 && now) *now = position;
    return outcome(position >= 0);
}
MSABI int32_t SetEndOfFile(void* handle) {
    const int file = fileOf(handle);
    return file < 0 ? 0 : outcome(!ftruncate(file, lseek(file, 0, SEEK_CUR)));
}
MSABI uint32_t GetFinalPathNameByHandleW(void* handle, char16_t* out, uint32_t space, uint32_t flags) {
    const int file = fileOf(handle);
    if (file < 0) return 0;
    if (flags & 3) return failed(errorPathNotFound, 0u); // Volume GUIDs and device names.
    char path[PATH_MAX];
    const auto length = readlink(("/proc/self/fd/" + std::to_string(file)).c_str(), path, sizeof path);
    if (length < 0) return uint32_t(outcome(false));
    return giveText(u"\\\\?\\" + widen(windowsPath({path, size_t(length)})), out, space);
}
MSABI int32_t DeviceIoControl(void*, uint32_t code, void*, uint32_t, void*, uint32_t, uint32_t* got, void*) {
    if (got) *got = 0;
    return failed(errorInvalidFunction, 0, std::to_string(code));
}

// ---- Folders and names
MSABI int32_t CreateDirectoryW(const char16_t* path, void*) {
    const auto name = pathOf(path);
    return outcome(!mkdir(name.c_str(), 0777), name);
}
MSABI int32_t CreateDirectoryExW(const char16_t*, const char16_t* path, void*) { return CreateDirectoryW(path, nullptr); }
MSABI int32_t CreateHardLinkW(const char16_t* path, const char16_t* existing, void*) {
    const auto name = pathOf(path);
    return outcome(!link(pathOf(existing).c_str(), name.c_str()), name);
}
MSABI uint8_t CreateSymbolicLinkW(const char16_t* path, const char16_t* target, uint32_t) {
    const auto name = pathOf(path);
    return uint8_t(outcome(!symlink(pathOf(target).c_str(), name.c_str()), name));
}
MSABI int32_t MoveFileExW(const char16_t* from, const char16_t* to, uint32_t flags) {
    const auto source = pathOf(from), target = pathOf(to);
    if (!renameat2(AT_FDCWD, source.c_str(), AT_FDCWD, target.c_str(), flags & 1 ? 0 : RENAME_NOREPLACE)) return 1; // MOVEFILE_REPLACE_EXISTING
    if (errno != EXDEV || !(flags & 2)) return outcome(false, source); // MOVEFILE_COPY_ALLOWED
    std::error_code error;
    std::filesystem::copy_file(source, target, flags & 1 ? std::filesystem::copy_options::overwrite_existing : std::filesystem::copy_options::none, error);
    if (!error) std::filesystem::remove(source, error);
    errno = error.value();
    return outcome(!error, source);
}
MSABI int32_t CopyFileW(const char16_t* from, const char16_t* to, int32_t keep) {
    const auto source = pathOf(from);
    std::error_code error;
    std::filesystem::copy_file(source, pathOf(to), keep ? std::filesystem::copy_options::none : std::filesystem::copy_options::overwrite_existing, error);
    if (error == std::errc::file_exists) return failed(errorFileExists, 0, source);
    errno = error.value();
    return outcome(!error, source);
}
MSABI int32_t GetDiskFreeSpaceExW(const char16_t* path, uint64_t* available, uint64_t* total, uint64_t* free) {
    const auto name = path ? pathOf(path) : std::string(".");
    struct statvfs disk;
    if (statvfs(name.c_str(), &disk)) return outcome(false, name);
    if (available) *available = disk.f_bavail * disk.f_frsize;
    if (total) *total = disk.f_blocks * disk.f_frsize;
    if (free) *free = disk.f_bfree * disk.f_frsize;
    return 1;
}
MSABI uint32_t GetCurrentDirectoryW(uint32_t space, char16_t* out) {
    std::error_code error;
    const auto path = std::filesystem::current_path(error);
    errno = error.value();
    return error ? uint32_t(outcome(false)) : giveText(widen(windowsPath(path.native())), out, space);
}
MSABI int32_t SetCurrentDirectoryW(const char16_t* path) { return failed(errorAccessDenied, 0, narrow(path)); } // It is the game's.
MSABI uint32_t GetTempPathW(uint32_t space, char16_t* out) {
    auto folder = std::getenv("TMPDIR");
    auto path = widen(windowsPath(folder && *folder == '/' ? folder : "/tmp"));
    if (!path.ends_with(u'\\')) path += u'\\';
    return giveText(path, out, space);
}
MSABI uint32_t GetFullPathNameW(const char16_t* path, uint32_t space, char16_t* out, char16_t** file) {
    const auto name = narrow(path);
    if (name.empty()) return failed(errorInvalidParameter, 0u);
    std::string full = name; // Names on drives that do not exist, and of devices, stay as they are.
    if (!name.starts_with("\\\\") && (name.size() < 2 || name[1] != ':' || (name[0] | 32) == 'z')) {
        std::error_code error;
        const auto absolute = std::filesystem::absolute(linuxPath(name), error);
        if (error) return errno = error.value(), uint32_t(outcome(false, name));
        full = windowsPath(absolute.lexically_normal().native());
    }
    const auto length = giveText(widen(full), out, space);
    if (file && length < space) {
        auto last = std::u16string_view(out, length).rfind(u'\\');
        *file = last + 1 < length ? out + last + 1 : nullptr;
    }
    return length;
}
MSABI int32_t PathRemoveFileSpecW(char16_t* path) {
    if (!path) return 0;
    const std::u16string_view text = path;
    const size_t root = text.size() > 2 && text[1] == u':' && text[2] == u'\\' ? 3 : text.starts_with(u'\\') ? 1 : 0;
    const auto slash = text.find_last_of(u"\\/");
    const size_t end = std::max(slash == text.npos ? 0 : slash, root);
    if (end >= text.size()) return 0;
    path[end] = 0;
    return 1;
}

struct FoundFile {
    FileAttributes about;
    uint32_t reparseTag, reserved;
    char16_t name[maxPath], shortName[14];
};
static_assert(sizeof(FoundFile) == 592);
struct Search {
    DIR* folder;
    std::string pattern;
    ~Search() { closedir(folder); }
};
bool findNext(Search& search, FoundFile& out) {
    while (auto entry = readdir(search.folder)) {
        if (fnmatch(search.pattern.c_str(), entry->d_name, FNM_NOESCAPE | FNM_CASEFOLD)) continue;
        const auto name = widen(entry->d_name);
        About about(dirfd(search.folder), entry->d_name);
        if (!about.found || name.size() >= maxPath) continue; // Gone in the meantime, or not for Windows.
        out = {};
        give(out.about, about);
        out.reparseTag = about.reparseTag();
        name.copy(out.name, name.size());
        return true;
    }
    return false;
}
MSABI void* FindFirstFileExW(const char16_t* path, uint32_t, FoundFile* out, uint32_t, void*, uint32_t) {
    const auto name = pathOf(path);
    const auto slash = name.rfind('/');
    auto folder = opendir(slash == name.npos ? "." : slash ? name.substr(0, slash).c_str() : "/");
    if (!folder) return failed(windowsError(errno), invalidHandle, name);
    auto pattern = name.substr(slash + 1);
    for (size_t at = 0; (at = pattern.find('[', at)) != pattern.npos; at += 3) pattern.replace(at, 1, "[[]"); // Not special to Windows.
    auto search = new Search{folder, pattern == "*.*" ? "*" : pattern};
    if (findNext(*search, *out)) return search;
    delete search;
    return failed(errorFileNotFound, invalidHandle, name);
}
MSABI int32_t FindNextFileW(void* search, FoundFile* out) {
    if (findNext(*static_cast<Search*>(search), *out)) return 1;
    lastError() = errorNoMoreFiles; // The usual end, not worth a trace.
    return 0;
}
MSABI int32_t FindClose(void* search) {
    if (search == invalidHandle) return failed(errorInvalidHandle, 0);
    delete static_cast<Search*>(search);
    return 1;
}
MSABI int32_t AreFileApisANSI() { return 1; }

const Export table[] = {
    ENTRY(AreFileApisANSI), ENTRY(CopyFileW), ENTRY(CreateDirectoryExW), ENTRY(CreateDirectoryW), ENTRY(CreateFileW),
    ENTRY(CreateHardLinkW), ENTRY(CreateSymbolicLinkW), ENTRY(DeviceIoControl), ENTRY(FindClose), ENTRY(FindFirstFileExW),
    ENTRY(FindNextFileW), ENTRY(GetCurrentDirectoryW), ENTRY(GetDiskFreeSpaceExW), ENTRY(GetFileAttributesExW), ENTRY(GetFileAttributesW),
    ENTRY(GetFileInformationByHandle), ENTRY(GetFileInformationByHandleEx), ENTRY(GetFinalPathNameByHandleW), ENTRY(GetFullPathNameW),
    ENTRY(GetTempPathW), ENTRY(MoveFileExW), ENTRY(PathRemoveFileSpecW), ENTRY(SetCurrentDirectoryW), ENTRY(SetEndOfFile),
    ENTRY(SetFileAttributesW), ENTRY(SetFileInformationByHandle), ENTRY(SetFilePointerEx), ENTRY(SetFileTime),
};
} // namespace
std::span<const Export> fileExports() { return table; }
} // namespace sotr::host
