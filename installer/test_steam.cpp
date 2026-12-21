#include "steam.hpp"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <cstdio>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "Line %d: %s failed\n", __LINE__, #condition); return 1; \
} } while (false)

static bool put(const QString& path, const QByteArray& data, bool executable = false) {
    QFile file(path);
    return QDir().mkpath(QFileInfo(path).path()) && file.open(QIODevice::WriteOnly) &&
           file.write(data) == data.size() &&
           (!executable || file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
}

static bool nativeGame(const QString& root) {
    return put(root + "/bin/ShadowOfTheTombRaider", "\x7f" "ELF", true) &&
           put(root + "/bin/signalwrapper", "wrapper", true) &&
           put(root + "/ShadowOfTheTombRaider.sh", "launcher", true);
}

int main() {
    using namespace installer;
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const QString home = QFileInfo(temp.path()).canonicalFilePath();
    const QString data = home + "/data home";
    CHECK(!home.isEmpty() && qputenv("HOME", home.toUtf8()) && qputenv("XDG_DATA_HOME", data.toUtf8()));
    CHECK(QDir::homePath() == home && findGames().isEmpty());

    const QString standard = "/steamapps/common/Shadow of the Tomb Raider";
    const QString steam = data + "/Steam";
    const QString local = steam + standard;
    CHECK(put(local + "/SOTTR.exe", "MZ", true));
    CHECK(findGames().isEmpty());
    CHECK(nativeGame(local)); // Proton leftovers do not invalidate a native install.
    CHECK(findGames() == QStringList{local});
    const QString binary = local + "/bin/ShadowOfTheTombRaider";
    CHECK(QFile::setPermissions(binary, QFile::ReadOwner | QFile::WriteOwner) && !isNativeGame(local));
    CHECK(put(binary, "MZ", true) && !isNativeGame(local));
    CHECK(put(binary, "\x7f" "ELF", true) && QFile::remove(local + "/bin/signalwrapper"));
    CHECK(!isNativeGame(local));
    CHECK(nativeGame(local) && !isNativeGame(local + "/bin"));

    const QString sd = home + "/SD #1 \\ \"Deck\"";
    const QString custom = sd + "/steamapps/common/My Game";
    const QString legacy = home + "/Older library";
    const QString ignored = home + "/Commented";
    CHECK(nativeGame(custom) && nativeGame(legacy + standard) && nativeGame(ignored + standard));
    const QString manifest = sd + "/steamapps/appmanifest_750920.acf";
    CHECK(put(manifest, R"("AppState" { "appid" "750920" "installdir" "My Game" })"));
    QString escaped = sd;
    escaped.replace("\\", "\\\\").replace("\"", "\\\"");
    CHECK(put(steam + "/steamapps/libraryfolders.vdf", QString(R"(
        "libraryfolders" {
            // "path" "%1"
            "0" { "path" "%2" }
            "1" { "path" // removable drive
                  "%3"  "apps" { "1234" "1" } }
        })").arg(ignored, steam, escaped).toUtf8()));
    CHECK(put(steam + "/config/libraryfolders.vdf",
              QString(R"("LibraryFolders" { "1" "%1" "2" "%1/" })").arg(legacy).toUtf8()));
    const QString alias = home + "/.steam/root";
    CHECK(QDir().mkpath(home + "/.steam") && QFile::link(steam, alias));
    const auto games = findGames();
    CHECK(games.size() == 3 && games.contains(local) && games.contains(custom) && games.contains(legacy + standard));

    CHECK(nativeGame(sd + "/steamapps/Outside") && nativeGame(sd + standard));
    CHECK(put(manifest, R"("AppState" { "installdir" "../Outside" })"));
    CHECK(findGames().size() == 2); // Neither traversal nor a fallback over an invalid manifest.

    const QString flatpak = home + "/.var/app/com.valvesoftware.Steam/.local/share/Steam" + standard;
    const QString snap = home + "/snap/steam/common/.local/share/Steam" + standard;
    const QString deck = home + "/.local/share/Steam" + standard;
    CHECK(nativeGame(flatpak) && nativeGame(snap) && nativeGame(deck));
    const auto all = findGames();
    CHECK(all.contains(flatpak) && all.contains(snap) && all.contains(deck));
}
