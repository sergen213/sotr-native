#include "steam.hpp"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <utility>

namespace installer {

bool isNativeGame(const QString& root) {
    if (!root.startsWith('/')) return false;
    const auto executable = [](const QFileInfo& file) { return file.isFile() && file.isExecutable(); };
    QFile game(root + "/bin/ShadowOfTheTombRaider");
    return executable(QFileInfo(game)) && executable(QFileInfo(root + "/bin/signalwrapper")) &&
           executable(QFileInfo(root + "/ShadowOfTheTombRaider.sh")) &&
           game.open(QIODevice::ReadOnly) && game.read(4) == "\x7f" "ELF";
}

static QRegularExpressionMatchIterator fields(const QString& path) {
    QFile file(path);
    if (!QFileInfo(file).isFile() || !file.open(QIODevice::ReadOnly)) return {};
    constexpr int limit = 4 * 1024 * 1024;
    const auto data = file.read(limit + 1);
    if (data.size() > limit || file.error() != QFile::NoError) return {};
    // Consume comments separately so quoted examples in them can't become fields.
    static const QRegularExpression pair(
        R"vdf(//[^\r\n]*|"(\w+)"(?:\s++|//[^\r\n]*)*"((?:[^"\\]++|\\.)*)")vdf");
    return pair.globalMatch(QString::fromUtf8(data));
}

static QString gameFolder(const QString& library) {
    const QString manifest = library + "/steamapps/appmanifest_750920.acf";
    if (!QFileInfo::exists(manifest)) return "Shadow of the Tomb Raider";
    QString name;
    auto entries = fields(manifest);
    while (entries.hasNext()) {
        const auto entry = entries.next();
        const QString key = entry.captured(1).toLower();
        if (key == "appid" && entry.captured(2) != "750920") return {};
        if (key == "installdir") name = entry.captured(2).replace("\\\"", "\"");
    }
    if (name == "." || name == ".." || name.contains('/') || name.contains('\\') || name.contains(QChar::Null))
        return {};
    return name;
}

QStringList findGames() {
    const QString home = QDir::homePath();
    const QString flatpak = home + "/.var/app/com.valvesoftware.Steam";
    const QString snap = home + "/snap/steam/common";
    QStringList clients{home + "/.local/share/Steam", home + "/.steam/root", home + "/.steam/steam",
                        flatpak + "/.local/share/Steam", flatpak + "/data/Steam",
                        flatpak + "/.steam/root", flatpak + "/.steam/steam",
                        snap + "/.local/share/Steam", snap + "/.steam/root", snap + "/.steam/steam"};
    const QString data = qEnvironmentVariable("XDG_DATA_HOME");
    if (data.startsWith('/')) clients.prepend(data + "/Steam");
    for (auto& client : clients) client = QFileInfo(client).canonicalFilePath();
    clients.removeAll(QString());
    clients.removeDuplicates();

    QStringList libraries = clients;
    for (const auto& client : std::as_const(clients)) {
        for (const auto* suffix : {"/steamapps/libraryfolders.vdf", "/config/libraryfolders.vdf"}) {
            auto entries = fields(client + suffix);
            while (entries.hasNext()) {
                const auto entry = entries.next();
                if (!entry.capturedView(2).startsWith('/')) continue;
                const auto key = entry.captured(1);
                bool numbered;
                (void)key.toUInt(&numbered);
                if (!numbered && key.compare("path", Qt::CaseInsensitive) != 0) continue;
                auto path = entry.captured(2);
                if (!path.contains(QChar::Null)) libraries << path.replace("\\\"", "\"").replace("\\\\", "\\");
            }
        }
    }
    libraries.removeDuplicates();
    QStringList games;
    for (const auto& library : std::as_const(libraries)) {
        const QString name = gameFolder(library);
        if (name.isEmpty()) continue;
        const QString root = QFileInfo(library + "/steamapps/common/" + name).canonicalFilePath();
        if (!games.contains(root) && isNativeGame(root)) games << root;
    }
    return games;
}
}
