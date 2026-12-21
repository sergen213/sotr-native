#include "install.hpp"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#define CHECK(condition) do { if (!(condition)) { qCritical() << __LINE__ << #condition; return 1; } } while (false)

static bool writeFile(const QString& path, const QByteArray& data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.flush();
}

static QByteArray contents(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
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
    const auto install = [&] { return installer::install(root, payload, image); };
    CHECK(writeFile(image, "installer"));
    CHECK(QDir().mkpath(bin));
    CHECK(QDir().mkdir(payload));
    CHECK(writeFile(payload + "/sotr-native.so", "library"));
    CHECK(writeFile(payload + "/run", "launcher"));
    CHECK(writeFile(payload + "/sotr.json", "manifest"));
    CHECK(writeFile(payload + "/extra", "ignored"));

    CHECK(!install().isEmpty());
    CHECK(!QFileInfo::exists(library) && !QFileInfo::exists(mod));
    CHECK(QFile::copy("/bin/true", bin + "/ShadowOfTheTombRaider"));
    CHECK(QFile::copy("/bin/true", bin + "/signalwrapper"));
    CHECK(QFile::copy("/bin/true", root + "/ShadowOfTheTombRaider.sh"));

    CHECK(install().isEmpty());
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
    CHECK(install().isEmpty());
    CHECK(contents(library) == "upgrade" && contents(mod + "/run") == "new launcher");
    CHECK(contents(mod + "/sotr.json") == "new manifest");
    CHECK(contents(mod + "/local.cpp") == "user edits");
    CHECK(contents(saved) == "new installer");
    CHECK(QDir().mkdir(mod + "/.git"));
    CHECK(writeFile(image, "should not overwrite") && !install().isEmpty());
    CHECK(contents(saved) == "new installer");
    CHECK(QDir().rmdir(mod + "/.git"));

    CHECK(writeFile(payload + "/sotr-native.so", "unsafe"));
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
