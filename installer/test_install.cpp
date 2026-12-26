#include "install.hpp"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <QTemporaryDir>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) { qCritical() << __LINE__ << #condition; return 1; } } while (false)

static bool writeFile(const QString& path, const QByteArray& data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.flush();
}

static QByteArray contents(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// Stands before glibc's: lets one exchange of the installer fail, also for root.
static int exchanges = 0, failing = 0;
extern "C" int renameat2(int from, const char* source, int to, const char* target, unsigned flags) noexcept {
    if (to != AT_FDCWD && ++exchanges == failing) {
        errno = EIO;
        return -1;
    }
    return int(syscall(SYS_renameat2, from, source, to, target, flags));
}

// Everything below a folder, so that nothing left behind goes unnoticed.
static QMap<QString, QByteArray> snapshot(const QString& root) {
    QMap<QString, QByteArray> found;
    QDirIterator it(root, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QFileInfo info(it.next());
        found[info.filePath()] = info.isSymLink() ? "link" : info.isDir() ? "folder" : "file " + contents(info.filePath());
    }
    return found;
}

int main() {
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const QString root = temp.filePath("Game Folder");
    const QString bin = root + "/bin";
    const QString mod = bin + "/sotr-native";
    const QString library = bin + "/sotr-native.so";
    const QString payload = temp.filePath("payload");
    const QString image = temp.filePath("Downloaded Installer.AppImage");
    const QStringList intel = {"libxess.dll", "libxess_fg.dll", "libxell.dll", "LICENSE.txt", "third-party-programs.txt",
                               "libvkd3d-proton-d3d12core.so", "vkd3d-proton.txt"};
    // As sha256sum does it in package.sh.
    const auto install = [&] {
        QByteArray sums;
        for (const auto& name : QStringList{"sotr-native.so", "sotr.json", "run"} + QStringList(intel).replaceInStrings(QRegularExpression("^"), "xess/"))
            sums += QCryptographicHash::hash(contents(payload + '/' + name), QCryptographicHash::Sha256).toHex() + "  " + name.toUtf8() + '\n';
        return writeFile(payload + "/SHA256SUMS", sums) ? installer::install(root, payload, image) : "No list";
    };
    CHECK(writeFile(image, "installer"));
    CHECK(QDir().mkpath(bin));
    CHECK(QDir().mkdir(payload));
    CHECK(writeFile(payload + "/sotr-native.so", "library"));
    CHECK(writeFile(payload + "/run", "launcher"));
    CHECK(writeFile(payload + "/sotr.json", "manifest"));
    CHECK(writeFile(payload + "/extra", "ignored"));
    const QString xess = mod + "/xess";
    CHECK(QDir().mkdir(payload + "/xess"));
    const auto pack = [&](const QByteArray& version) {
        for (const auto& name : intel) {
            if (!writeFile(payload + "/xess/" + name, "MZ" + name.toUtf8() + QByteArray(100'000, '\0') + version))
                return false;
        }
        return true;
    };
    const auto delivered = [&] {
        for (const auto& name : intel) {
            if (contents(xess + '/' + name) != contents(payload + "/xess/" + name))
                return false;
        }
        return true;
    };
    // Whatever goes wrong, the game folder is as before: each exchange once, then a disk that is full
    // for the first small file and one that is full for the last bytes of a large one.
    signal(SIGXFSZ, SIG_IGN);
    const auto undone = [&] {
        const auto before = snapshot(root);
        const int count = 4 + int(intel.size());
        for (failing = 1; failing <= count; ++failing) {
            exchanges = 0;
            if (install().isEmpty() || snapshot(root) != before) {
                qCritical() << "exchange" << failing;
                return false;
            }
        }
        failing = 0;
        rlimit old;
        getrlimit(RLIMIT_FSIZE, &old);
        for (const auto& size : {QFileInfo(payload + "/run").size(), QFileInfo(payload + "/xess/libxess.dll").size()}) {
            const rlimit full{rlim_t(size - 1), old.rlim_max};
            setrlimit(RLIMIT_FSIZE, &full);
            const auto error = installer::install(root, payload, image);
            setrlimit(RLIMIT_FSIZE, &old);
            if (!error.startsWith("Cannot stage") || snapshot(root) != before) {
                qCritical() << "full disk" << size << error;
                return false;
            }
        }
        return true;
    };
    CHECK(pack("1"));

    CHECK(!install().isEmpty());
    CHECK(!QFileInfo::exists(library) && !QFileInfo::exists(mod));
    CHECK(QFile::copy("/bin/true", bin + "/ShadowOfTheTombRaider"));
    CHECK(QFile::copy("/bin/true", bin + "/signalwrapper"));
    CHECK(QFile::copy("/bin/true", root + "/ShadowOfTheTombRaider.sh"));

    CHECK(undone());
    CHECK(install().isEmpty() && delivered());
    CHECK(!QFileInfo(xess + "/libxess.dll").isExecutable());
    CHECK(contents(library) == "library");
    const QString saved = bin + '/' + installer::imageName;
    CHECK(contents(saved) == "installer" && QFileInfo(saved).isExecutable());
    CHECK(installer::install(root, payload, saved).isEmpty());
    CHECK(contents(saved) == "installer");
    CHECK(writeFile(image, "new installer"));
    CHECK(contents(mod + "/run") == "launcher" && QFileInfo(mod + "/run").isExecutable());
    CHECK(contents(mod + "/sotr.json") == "manifest");
    CHECK(!QFileInfo::exists(mod + "/extra") && !QFileInfo::exists(bin + "/extra"));

    CHECK(writeFile(mod + "/local.cpp", "user edits"));
    CHECK(writeFile(payload + "/sotr-native.so", "upgrade"));
    CHECK(writeFile(payload + "/run", "new launcher"));
    CHECK(QFile::remove(payload + "/sotr.json"));
    CHECK(!install().isEmpty());
    CHECK(contents(library) == "library" && contents(mod + "/run") == "launcher");
    CHECK(writeFile(payload + "/sotr.json", "new manifest"));
    CHECK(pack("2") && !delivered());
    CHECK(writeFile(xess + "/notes.txt", "player's own") && QFile::remove(xess + "/libxell.dll"));
    CHECK(undone());
    CHECK(install().isEmpty() && delivered());
    CHECK(contents(xess + "/notes.txt") == "player's own");
    CHECK(contents(library) == "upgrade" && contents(mod + "/run") == "new launcher");
    CHECK(contents(mod + "/sotr.json") == "new manifest");
    CHECK(contents(mod + "/local.cpp") == "user edits");
    CHECK(contents(saved) == "new installer");
    CHECK(QDir().mkdir(mod + "/.git"));
    CHECK(writeFile(image, "should not overwrite") && !install().isEmpty());
    CHECK(contents(saved) == "new installer");
    CHECK(QDir().rmdir(mod + "/.git"));

    const auto whole = contents(payload + "/xess/libxess.dll");
    CHECK(writeFile(payload + "/xess/libxess.dll", whole.chopped(1)));
    CHECK(!whole.isEmpty() && installer::install(root, payload, image).startsWith("libxess.dll is damaged"));
    CHECK(writeFile(payload + "/xess/libxess.dll", whole));
    CHECK(writeFile(payload + "/sotr-native.so", "unsafe"));
    const auto refused = [&] {
        const auto before = snapshot(root);
        return !install().isEmpty() && snapshot(root) == before;
    };
    CHECK(QFile::rename(payload + "/xess/libxess.dll", temp.filePath("kept.dll")));
    CHECK(refused());
    CHECK(QFile::link(temp.filePath("kept.dll"), payload + "/xess/libxess.dll"));
    CHECK(refused());
    CHECK(QFile::remove(payload + "/xess/libxess.dll") && QFile::rename(temp.filePath("kept.dll"), payload + "/xess/libxess.dll"));
    CHECK(QFile::remove(xess + "/libxess.dll") && QFile::link(mod + "/local.cpp", xess + "/libxess.dll"));
    CHECK(refused());
    CHECK(QDir().rename(xess, root + "/elsewhere") && QFile::link(root + "/elsewhere", xess));
    CHECK(refused());
    CHECK(QFile::remove(xess) && writeFile(xess, "a file"));
    CHECK(refused());
    CHECK(QFile::remove(xess));
    CHECK(QFile::remove(mod + "/run"));
    CHECK(QDir().mkdir(mod + "/run"));
    CHECK(writeFile(mod + "/run/keep", "not ours"));
    CHECK(!install().isEmpty());
    CHECK(contents(mod + "/run/keep") == "not ours" && contents(library) == "upgrade");
    CHECK(QDir().rename(mod + "/run", mod + "/saved"));
    CHECK(QFile::link(mod + "/local.cpp", mod + "/run"));
    CHECK(!install().isEmpty());
    CHECK(QFileInfo(mod + "/run").isSymLink() && contents(mod + "/local.cpp") == "user edits");
    CHECK(contents(library) == "upgrade");

    CHECK(QDir().rename(mod, temp.filePath("checkout")));
    CHECK(QFile::link(temp.path(), mod));
    CHECK(!install().isEmpty());
    CHECK(!QFileInfo::exists(temp.filePath("run")) && contents(library) == "upgrade");
    return 0;
}
