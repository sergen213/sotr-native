#include "install.hpp"
#include "update.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QProcess>
#include <QTemporaryDir>

#include <csignal>
#include <sys/resource.h>

#define CHECK(condition) do { if (!(condition)) { qCritical() << __LINE__ << #condition; return 1; } } while (false)

static bool save(const QString& path, const QByteArray& data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.flush();
}

static QByteArray load(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// Keep the real Qt reply, streaming and event loop, but never contact GitHub.
class Fixture final : public QNetworkAccessManager {
public:
    QDir files;
    int images = 0;

    QNetworkReply* createRequest(Operation op, const QNetworkRequest& request, QIODevice* data) override {
        const QString name = request.url().fileName();
        if (request.url() != QUrl("https://github.com/sergen213/sotr-native/releases/latest/download/" + name))
            qFatal("Unexpected update URL");
        if (name.endsWith(".AppImage"))
            ++images;
        return QNetworkAccessManager::createRequest(op, QNetworkRequest(QUrl::fromLocalFile(files.filePath(name))), data);
    }
};

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    // The signed fixture is this executable. Only a valid launch can write the receipt. Like the real one it brings
    // its own files, so an older updater delivers what it has never heard of.
    if (argc == 3 && app.arguments()[1] == "--upgrade") {
        CHECK(qEnvironmentVariableIsEmpty("APPDIR") && qEnvironmentVariableIsEmpty("APPIMAGE"));
        CHECK(qEnvironmentVariableIsEmpty("QT_PLUGIN_PATH") && qEnvironmentVariableIsEmpty("LD_LIBRARY_PATH"));
        CHECK(qEnvironmentVariable("APPIMAGE_EXTRACT_AND_RUN") == "1");
        const auto root = app.arguments()[2];
        CHECK(QDir::isAbsolutePath(root) && save(root + "/receipt", "upgraded"));
        return installer::install(root, QFileInfo(root).dir().filePath("payload"), app.applicationFilePath()).isEmpty() ? 0 : 1;
    }

    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const auto root = tmp.filePath("Game Folder");
    const auto mod = root + "/bin/sotr-native";
    const auto ready = mod + "/.update-ready";
    const auto receipt = root + "/receipt";
    const auto signer = tmp.filePath("sign.sh");
    const auto key = tmp.filePath("test.pem");
    const auto pub = tmp.filePath("release-public.pem");
    const auto asset = tmp.filePath("SOTR-Native-Installer-x86_64.AppImage");
    const auto manifest = tmp.filePath("manifest.txt");
    const auto signature = tmp.filePath("manifest.sig");
    const auto payload = tmp.filePath("payload");
    CHECK(QDir().mkpath(mod) && QDir().mkpath(payload + "/xess"));
    for (const auto name : {"/ShadowOfTheTombRaider.sh", "/bin/ShadowOfTheTombRaider", "/bin/signalwrapper"})
        CHECK(QFile::copy("/bin/true", root + name));
    const QStringList files = {"sotr-native.so", "run", "sotr.json", "xess/libxess.dll", "xess/libxess_fg.dll", "xess/libxell.dll",
                               "xess/LICENSE.txt", "xess/third-party-programs.txt", "xess/libvkd3d-proton-d3d12core.so",
                               "xess/vkd3d-proton.txt"};
    // Larger than the image: a disk can hold the update and still be too small to install it.
    const auto imageSize = QFileInfo(app.applicationFilePath()).size();
    QByteArray sums;
    for (const auto& name : files) {
        const auto data = "new " + name.toUtf8() + QByteArray(name == "xess/libxess.dll" ? imageSize + 200'000 : 0, 'x');
        CHECK(save(payload + '/' + name, data));
        sums += QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex() + "  " + name.toUtf8() + '\n';
    }
    CHECK(save(payload + "/SHA256SUMS", sums));
    const auto left = [&] { return QDir(mod).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot); };
    CHECK(QFile::copy(QFileInfo(__FILE__).dir().filePath("sign.sh"), signer));
    CHECK(QFile::copy(app.applicationFilePath(), asset));
    CHECK(QProcess::execute("openssl", {"genpkey", "-algorithm", "ED25519", "-out", key}) == 0);
    CHECK(QProcess::execute("openssl", {"pkey", "-in", key, "-pubout", "-out", pub}) == 0);
    const auto pem = load(pub);
    const auto sign = [&](const QString& version) {
        return QProcess::execute("bash", {signer, version, key, asset}) == 0;
    };
    Fixture fixture;
    fixture.files = QDir(tmp.path());
    const auto check = [&] { return installer::detail::checkUpdate(root, pem, fixture); };
    const auto apply = [&] { return installer::applyUpdate(root, pem); };
    CHECK(sign(SOTR_VERSION) && check() == 0 && !QFileInfo::exists(ready));
    CHECK(sign("0.0.0") && check() != 0 && !QFileInfo::exists(ready));
    CHECK(save(ready, load(manifest) + load(signature) + load(asset)));
    CHECK(apply() != 0 && !QFileInfo::exists(ready) && !QFileInfo::exists(receipt));
    CHECK(!sign("01.2.3"));
    const auto other = tmp.filePath("other.pem");
    CHECK(QProcess::execute("openssl", {"genpkey", "-algorithm", "ED25519", "-out", other}) == 0);
    CHECK(QProcess::execute("bash", {signer, "999999.10.0", other, asset}) != 0);
    CHECK(sign("999999.10.0"));
    const auto sig = load(signature);
    const auto text = load(manifest);
    CHECK(QFile::remove(signature) && check() != 0);
    CHECK(save(signature, sig + 'x') && check() != 0);
    CHECK(save(signature, sig) && save(manifest, text + '\n') && check() != 0);
    CHECK(QProcess::execute("openssl", {"pkeyutl", "-sign", "-rawin", "-inkey", key, "-in", manifest,
                                       "-out", signature}) == 0);
    CHECK(check() != 0 && fixture.images == 0 && !QFileInfo::exists(ready));
    CHECK(save(manifest, text) && save(signature, sig));
    CHECK(QFile::rename(asset, asset + ".saved") && save(asset, "tampered"));
    CHECK(check() != 0 && !QFileInfo::exists(ready));
    CHECK(QFile::remove(asset) && QFile::rename(asset + ".saved", asset));
    CHECK(QFile::link(asset, ready));
    CHECK(check() != 0 && apply() != 0 && QFileInfo(ready).isSymLink());
    CHECK(QFile::remove(ready));

    signal(SIGXFSZ, SIG_IGN);
    rlimit limit;
    CHECK(getrlimit(RLIMIT_FSIZE, &limit) == 0);
    // Stands for a full disk, here and in the image that is started.
    const auto full = [&](qint64 size, const auto& action) {
        const rlimit small{rlim_t(size), limit.rlim_max};
        setrlimit(RLIMIT_FSIZE, &small);
        const int result = action();
        setrlimit(RLIMIT_FSIZE, &limit);
        return result;
    };
    CHECK(full(imageSize - 1, check) != 0 && left().isEmpty());

    CHECK(check() == 0);
    const auto package = load(ready);
    CHECK(package == text + sig + load(asset));
    for (qsizetype offset : {text.size(), package.size() - 1}) {
        auto corrupted = package;
        corrupted[offset] ^= 1;
        CHECK(save(ready, corrupted));
        CHECK(apply() != 0 && !QFileInfo::exists(ready) && !QFileInfo::exists(receipt));
    }
    CHECK(save(ready, package));
    for (const auto name : {"APPDIR", "APPIMAGE", "QT_PLUGIN_PATH", "LD_LIBRARY_PATH"})
        qputenv(name, tmp.path().toUtf8());
    qputenv("APPIMAGE_EXTRACT_AND_RUN", "1");
    CHECK(full(imageSize - 1, apply) != 0 && !QFileInfo::exists(receipt) && left().isEmpty());
    CHECK(save(ready, package));
    CHECK(full(imageSize + 100'000, apply) != 0 && QFile::remove(receipt) && left().isEmpty());
    CHECK(!QFileInfo::exists(root + "/bin/sotr-native.so"));
    CHECK(save(ready, package));
    CHECK(apply() == 0 && load(receipt) == "upgraded" && !QFileInfo::exists(ready));
    for (const auto& name : files)
        CHECK(load((name == "sotr-native.so" ? root + "/bin/" : mod + '/') + name) == load(payload + '/' + name));
    CHECK(load(root + "/bin/" + installer::imageName) == load(asset));
    CHECK(QFile::remove(receipt));
    CHECK(apply() == 0 && !QFileInfo::exists(receipt));
    return 0;
}
