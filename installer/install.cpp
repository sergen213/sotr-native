#include "install.hpp"
#include "steam.hpp"

#include <QCryptographicHash>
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
    for (const auto& folder : {payload, payload + "/xess"}) {
        const QFileInfo source(folder);
        if (!source.isAbsolute() || source.isSymLink() || !source.isDir())
            return "The installer payload folder is missing or unsafe.";
    }

    // Pin all destination directories so a symlink cannot redirect the update.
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
    int xess = mod < 0 ? -1 : openat(mod, "xess", flags);
    if (mod >= 0 && xess < 0 && errno != ENOENT)
        return "Cannot open bin/sotr-native/xess. It must be a folder, not a symbolic link.";
    const auto closeXess = qScopeGuard([&] { if (xess >= 0) close(xess); });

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
                    {"libxess.dll", xess, 0644, payload + "/xess/libxess.dll"},
                    {"libxess_fg.dll", xess, 0644, payload + "/xess/libxess_fg.dll"},
                    {"libxell.dll", xess, 0644, payload + "/xess/libxell.dll"},
                    {"LICENSE.txt", xess, 0644, payload + "/xess/LICENSE.txt"},
                    {"third-party-programs.txt", xess, 0644, payload + "/xess/third-party-programs.txt"},
                    {"libvkd3d-proton-d3d12core.so", xess, 0755, payload + "/xess/libvkd3d-proton-d3d12core.so"},
                    {"vkd3d-proton.txt", xess, 0644, payload + "/xess/vkd3d-proton.txt"},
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

    QFile list(payload + "/SHA256SUMS");
    if (!list.open(QIODevice::ReadOnly))
        return "Missing, empty or unsafe installer file: SHA256SUMS";
    const auto sums = list.readAll().split('\n');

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
        if (file.source == appImage)
            continue;
        // The AppImage runtime does not notice a full disk while it unpacks and leaves files cut short.
        QFile copy(path);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!copy.open(QIODevice::ReadOnly) || !hash.addData(&copy) ||
            !sums.contains(hash.result().toHex() + "  " + file.source.mid(payload.size() + 1).toUtf8()))
            return QString("%1 is damaged. Free some space in the temporary folder and try again.").arg(file.name);
    }

    bool newMod = false, newXess = false;
    const auto create = [&](int parent, const char* name, int& dir, bool& created) {
        if (dir >= 0)
            return true;
        created = mkdirat(parent, name, 0755) == 0;
        if (created)
            dir = openat(parent, name, flags);
        return dir >= 0;
    };
    const auto removeNew = [&] {
        if (newXess)
            unlinkat(mod, "xess", AT_REMOVEDIR);
        if (newMod)
            unlinkat(bin, "sotr-native", AT_REMOVEDIR);
    };
    if (!create(bin, "sotr-native", mod, newMod) || !create(mod, "xess", xess, newXess)) {
        const auto error = QString("Cannot create bin/sotr-native/xess: %1").arg(strerror(errno));
        removeNew();
        return error;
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
        removeNew();
        if (!stage.autoRemove())
            error += "\nCould not undo every change. Recovery files: " + binPath + '/' + QFileInfo(stage.path()).fileName();
        return error;
    }
    return {};
}

}
