#include "install.hpp"
#include "steam.hpp"

#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace installer {

QString install(const QString& root, const QString& payload, const QString& appImage) {
    if (!isNativeGame(root))
        return "Select the game folder containing the native Linux version of Shadow of the Tomb Raider.";
    if (QFileInfo::exists(root + "/bin/sotr-native/.git"))
        return "This game folder contains a source checkout. Use the source build instead of replacing your changes.";
    const QFileInfo source(payload);
    if (!source.isAbsolute() || source.isSymLink() || !source.isDir())
        return "The installer payload folder is missing or unsafe.";

    // Pin both destination directories so a symlink cannot redirect the update.
    constexpr int flags = O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
    const QString binPath = root + "/bin";
    const int bin = open(QFile::encodeName(binPath), flags);
    if (bin < 0)
        return "Cannot open the game's bin folder. It must not be a symbolic link.";
    const auto closeBin = qScopeGuard([&] { close(bin); });
    if (flock(bin, LOCK_EX | LOCK_NB) != 0)
        return "Another installation is using this game folder. Try again after it finishes.";
    int mod = openat(bin, "sotr-native", flags);
    if (mod < 0 && errno != ENOENT)
        return "Cannot open bin/sotr-native. It must be a folder, not a symbolic link.";
    const auto closeMod = qScopeGuard([&] { if (mod >= 0) close(mod); });

    struct File {
        const char* name;
        const int& dir;
        mode_t mode;
        QString source;
        bool exists = false;
        QByteArray staged = {};
    };
    File files[] = {{"sotr-native.so", bin, 0755, payload + "/sotr-native.so"},
                    {"sotr.json", mod, 0644, payload + "/sotr.json"},
                    {"run", mod, 0755, payload + "/run"},
                    {imageName, bin, 0755, appImage}};
    for (auto& file : files) {
        const QFileInfo input(file.source);
        if (!input.isAbsolute() || input.isSymLink() || !input.isFile() || !input.isReadable() || input.size() == 0)
            return QString("Missing, empty or unsafe installer file: %1").arg(file.name);
        if (file.dir < 0)
            continue;
        struct stat info;
        file.exists = fstatat(file.dir, file.name, &info, AT_SYMLINK_NOFOLLOW) == 0;
        if (file.exists ? !S_ISREG(info.st_mode) : errno != ENOENT)
            return QString("Cannot safely replace %1. Check for symbolic links or non-regular files.").arg(file.name);
    }

    QTemporaryDir stage(QString("/proc/self/fd/%1/.sotr-install-XXXXXX").arg(bin));
    if (!stage.isValid())
        return "Cannot stage files in the game's bin folder: " + stage.errorString();
    for (auto& file : files) {
        const QString path = stage.filePath(file.name);
        file.staged = QFile::encodeName(path);
        QFile input(file.source);
        if (!input.copy(path))
            return QString("Cannot stage %1: %2").arg(file.name, input.errorString());
        if (chmod(file.staged, file.mode) != 0)
            return QString("Cannot set permissions on %1: %2").arg(file.name, strerror(errno));
    }

    const bool createMod = mod < 0;
    if (createMod) {
        if (mkdirat(bin, "sotr-native", 0755) != 0)
            return QString("Cannot create bin/sotr-native: %1").arg(strerror(errno));
        mod = openat(bin, "sotr-native", flags);
        if (mod < 0) {
            unlinkat(bin, "sotr-native", AT_REMOVEDIR);
            return "Cannot open the new bin/sotr-native folder.";
        }
    }

    // Exchange keeps the previous version in staging until every file commits.
    for (auto& file : files) {
        const bool installed = renameat2(AT_FDCWD, file.staged, file.dir, file.name,
                                         file.exists ? RENAME_EXCHANGE : RENAME_NOREPLACE) == 0;
        // Never let staging cleanup delete a folder swapped in after preflight.
        struct stat backup;
        if (installed && (!file.exists || (lstat(file.staged, &backup) == 0 && S_ISREG(backup.st_mode))))
            continue;
        QString error = installed ? QString("Destination changed during installation: %1").arg(file.name)
                                  : QString("Cannot install %1: %2").arg(file.name, strerror(errno));
        auto* end = installed ? &file + 1 : &file;
        while (end != files) {
            const auto* old = --end;
            const int result = old->exists
                ? renameat2(AT_FDCWD, old->staged, old->dir, old->name, RENAME_EXCHANGE)
                : unlinkat(old->dir, old->name, 0);
            if (result != 0)
                stage.setAutoRemove(false);
        }
        if (createMod)
            unlinkat(bin, "sotr-native", AT_REMOVEDIR);
        if (!stage.autoRemove())
            error += "\nCould not undo every change. Recovery files: " + binPath + '/' + QFileInfo(stage.path()).fileName();
        return error;
    }
    return {};
}

}
