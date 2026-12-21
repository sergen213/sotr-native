#include "update.hpp"

#include <QBuffer>
#include <QCryptographicHash>
#include <QEventLoop>
#include <QFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>
#include <QVersionNumber>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace installer {
namespace {

constexpr char asset[] = "SOTR-Native-Installer-x86_64.AppImage";
constexpr char ready[] = ".update-ready";
constexpr int manifestLimit = 256, signatureSize = 64;
constexpr qint64 imageLimit = 256 * 1024 * 1024;

int openMod(const QString& root) {
    if (!root.startsWith('/'))
        return -1;
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    const int bin = open(QFile::encodeName(root + "/bin"), flags);
    if (bin < 0)
        return -1;
    const int mod = openat(bin, "sotr-native", flags);
    close(bin);
    return mod;
}

bool authentic(const QByteArray& pem, const QByteArray& text, const QByteArray& signature) {
    if (signature.size() != signatureSize || text.size() > manifestLimit)
        return false;
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pem.constData(), int(pem.size())), BIO_free);
    if (!bio)
        return false;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    return key && EVP_PKEY_is_a(key.get(), "ED25519") && ctx &&
           EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) == 1 &&
           EVP_DigestVerify(ctx.get(), reinterpret_cast<const unsigned char*>(signature.constData()), signature.size(),
                            reinterpret_cast<const unsigned char*>(text.constData()), text.size()) == 1;
}

struct Release {
    QVersionNumber version;
    QByteArray sha256;
};

Release verify(const QByteArray& pem, const QByteArray& text, const QByteArray& signature) {
    if (!authentic(pem, text, signature) || !text.endsWith('\n'))
        return {};
    const auto fields = text.chopped(1).split(' ');
    if (fields.size() != 3 || fields[0] != asset)
        return {};
    const auto version = QVersionNumber::fromString(QString::fromLatin1(fields[1]));
    const auto digest = QByteArray::fromHex(fields[2]);
    if (version.segmentCount() != 3 || version.toString().toLatin1() != fields[1] ||
        digest.size() != 32 || digest.toHex() != fields[2])
        return {};
    return {version, digest};
}

// Drain only available bytes; never let either a reply or the pending file grow without bound.
bool drain(QIODevice& from, QIODevice& to, qint64& remaining, QCryptographicHash* hash) {
    char chunk[64 * 1024];
    while (from.bytesAvailable() > 0) {
        const auto n = from.read(chunk, sizeof(chunk));
        if (n <= 0 || n > remaining || to.write(chunk, n) != n)
            return false;
        remaining -= n;
        if (hash)
            hash->addData(QByteArrayView(chunk, n));
    }
    return true;
}

bool download(QNetworkAccessManager& network, const char* name, QIODevice& out, qint64 limit,
              QCryptographicHash* hash = nullptr) {
    QNetworkRequest request(QUrl(QStringLiteral("https://github.com/sergen213/sotr-native/releases/latest/download/") + name));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setMaximumRedirectsAllowed(5);
    request.setRawHeader("Accept-Encoding", "identity");
    request.setTransferTimeout(10000);
    std::unique_ptr<QNetworkReply> reply(network.get(request));
    reply->setReadBufferSize(64 * 1024);
    QEventLoop loop;
    qint64 remaining = limit;
    bool ok = true;
    QObject::connect(reply.get(), &QIODevice::readyRead, &loop, [&] {
        if (!drain(*reply, out, remaining, hash)) {
            ok = false;
            reply->abort();
        }
    });
    QObject::connect(reply.get(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(hash ? 120000 : 15000, &loop, &QEventLoop::quit);
    if (!reply->isFinished())
        loop.exec();
    const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
    return ok && reply->isFinished() && reply->error() == QNetworkReply::NoError &&
           (!status.isValid() || status.toInt() == 200) && drain(*reply, out, remaining, hash) && remaining < limit;
}

int upgrade(const QString& root, QFile& pending, const QByteArray& pem, const QString& path) {
    const auto text = pending.readLine(manifestLimit + 1);
    const auto signature = pending.read(signatureSize);
    const Release release = verify(pem, text, signature);
    if (release.version <= QVersionNumber::fromString(QStringLiteral(SOTR_VERSION)))
        return 1;

    QFile image(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 remaining = imageLimit;
    if (!image.open(QIODevice::WriteOnly | QIODevice::NewOnly) || !drain(pending, image, remaining, &hash) ||
        remaining == imageLimit || pending.error() != QFile::NoError || hash.result() != release.sha256 ||
        !image.flush() || fchmod(image.handle(), 0500) != 0)
        return 1;

    // Reopen the same inode read-only, then drop the writer before exec. Inherit the descriptor
    // so the runtime can still resolve its AppImage even after the updater closes its own files.
    const int fd = open(QByteArray("/proc/self/fd/") + QByteArray::number(image.handle()), O_RDONLY);
    if (fd < 0)
        return 1;
    const auto closeImage = qScopeGuard([&] { close(fd); });
    image.close();
    QProcessEnvironment env;
    env.insert("PATH", "/usr/bin:/bin");
    for (const auto* name : {"HOME", "LANG", "LC_ALL", "TMPDIR", "XDG_RUNTIME_DIR", "APPIMAGE_EXTRACT_AND_RUN"}) {
        if (qEnvironmentVariableIsSet(name))
            env.insert(name, qEnvironmentVariable(name));
    }
    QProcess process;
    process.setProcessEnvironment(env);
    process.start(QString("/proc/self/fd/%1").arg(fd), {"--upgrade", root});
    return process.waitForFinished(-1) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 ? 0 : 1;
}

}

int checkUpdate(const QString& root, const QByteArray& publicPem) {
    QNetworkAccessManager network;
    return detail::checkUpdate(root, publicPem, network);
}

int detail::checkUpdate(const QString& root, const QByteArray& publicPem, QNetworkAccessManager& network) {
    QBuffer text, sig;
    if (!text.open(QIODevice::WriteOnly) || !sig.open(QIODevice::WriteOnly) ||
        !download(network, "manifest.txt", text, manifestLimit) || !download(network, "manifest.sig", sig, signatureSize))
        return 1;
    const Release release = verify(publicPem, text.data(), sig.data());
    const auto current = QVersionNumber::fromString(QStringLiteral(SOTR_VERSION));
    if (release.version <= current)
        return release.version == current ? 0 : 1;

    const int mod = openMod(root);
    if (mod < 0)
        return 1;
    const auto closeMod = qScopeGuard([&] { close(mod); });
    struct stat existing;
    if (fstatat(mod, ready, &existing, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
        return 1;
    QTemporaryDir stage(QString("/proc/self/fd/%1/.download-XXXXXX").arg(mod));
    if (!stage.isValid())
        return 1;
    // One atomic envelope: canonical manifest line, 64 signature bytes, then the image.
    QFile file(stage.filePath(ready));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly) || fchmod(file.handle(), 0600) != 0 ||
        file.write(text.data()) != text.size() || file.write(sig.data()) != signatureSize ||
        !download(network, asset, file, imageLimit, &hash) || hash.result() != release.sha256 ||
        !file.flush() || fsync(file.handle()) != 0)
        return 1;
    return renameat2(AT_FDCWD, QFile::encodeName(file.fileName()), mod, ready, RENAME_NOREPLACE) == 0 ? 0 : 1;
}

int applyUpdate(const QString& root, const QByteArray& publicPem) {
    const int mod = openMod(root);
    if (mod < 0)
        return 1;
    const auto closeMod = qScopeGuard([&] { close(mod); });
    const int fd = openat(mod, ready, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : 1;
    const auto closeFile = qScopeGuard([&] { close(fd); });
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_nlink != 1)
        return 1;
    QTemporaryDir stage(QString("/proc/self/fd/%1/.apply-XXXXXX").arg(mod));
    if (!stage.isValid())
        return 1;
    const auto claimed = QFile::encodeName(stage.filePath(ready));
    if (renameat2(mod, ready, AT_FDCWD, claimed, RENAME_NOREPLACE) != 0)
        return 1;
    struct stat moved;
    if (lstat(claimed, &moved) != 0 || moved.st_dev != info.st_dev || moved.st_ino != info.st_ino) {
        if (renameat2(AT_FDCWD, claimed, mod, ready, RENAME_NOREPLACE) != 0)
            stage.setAutoRemove(false);
        return 1;
    }
    QFile pending;
    if (!pending.open(fd, QIODevice::ReadOnly))
        return 1;
    return upgrade(root, pending, publicPem, stage.filePath(asset));
}

}
