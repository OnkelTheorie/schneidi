// SPDX-License-Identifier: AGPL-3.0-only
// ONNX Runtime download with automatic fallback (engine/Extensions):
// - catalog entry uses the smaller GitHub release archive first and pins the NuGet package as fallback
// - primary OK -> GitHub layout installed (lib/ + LICENSE + ThirdPartyNotices.txt, *.pdb/*.lib stripped), fallback
//   never fetched
// - primary fails (HTTP 404, wrong checksum, wrong size, missing file://) -> fallback installed automatically in one
//   action, progress continues, library + providers_shared + notices found in the same folder, source only in the log
// - both fail -> clear error naming both sources, no leftover .part files, existing install kept
// - reusing one Installer resets fallback state cleanly
// Never downloads from the internet (local loopback HTTP server and local file:// archives only).
#include "check.h"

#include "core/I18n.h"
#include "core/Zip.h"
#include "engine/Extensions.h"

#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QNetworkProxyFactory>
#include <QProcess>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include <functional>

namespace {

#ifdef Q_OS_WIN
const QString kNugetPrefix = "runtimes/win-x64/native/";
const QString kLibrary = "onnxruntime.dll";
const QString kProvider = "onnxruntime_providers_shared.dll";
const QString kGitHubDir = "onnxruntime-win-x64-1.20.1";
#else
const QString kNugetPrefix = "runtimes/linux-x64/native/";
const QString kLibrary = "libonnxruntime.so";
const QString kProvider = "libonnxruntime_providers_shared.so";
const QString kGitHubDir = "onnxruntime-linux-x64-1.20.1";
#endif

struct ArchiveData {
    QString path;
    QByteArray bytes;
    QByteArray sha256;
};

struct InstallResult {
    bool ok = false;
    QString message;
    int progressCalls = 0;
    qint64 lastReceived = -1;
    qint64 lastTotal = -1;
};

// Minimal local HTTP server on 127.0.0.1 for testing downloads without network access
class LocalServer : public QObject {
public:
    struct Response {
        int status = 200;
        QByteArray body;
    };

    QTcpServer server;
    QHash<QString, Response> routes;
    QSet<QString> holdPaths;
    std::function<void(const QString&)> onRequest;
    QStringList requested;

    LocalServer()
    {
        server.listen(QHostAddress::LocalHost);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* s = server.nextPendingConnection()) {
                auto* buffer = new QByteArray;
                auto* answered = new bool(false);
                connect(s, &QTcpSocket::disconnected, s, [s, buffer, answered] {
                    delete buffer;
                    delete answered;
                    s->deleteLater();
                });
                connect(s, &QTcpSocket::readyRead, s, [this, s, buffer, answered] {
                    if (*answered) return;
                    *buffer += s->readAll();
                    const qsizetype headerEnd = buffer->indexOf("\r\n\r\n");
                    if (headerEnd < 0) return;
                    *answered = true;
                    const QByteArray firstLine = buffer->left(buffer->indexOf("\r\n"));
                    const QList<QByteArray> parts = firstLine.split(' ');
                    const QString path = parts.size() >= 2 ? QString::fromLatin1(parts[1]) : QString();
                    requested << path;
                    if (onRequest) onRequest(path);
                    if (holdPaths.contains(path)) return;
                    const Response resp = routes.value(path, Response{404, "not found"});
                    const char* reason = resp.status == 200 ? "OK" : resp.status == 404 ? "Not Found" : "Error";
                    s->write(QString("HTTP/1.1 %1 %2\r\nContent-Type: application/octet-stream\r\n"
                                     "Content-Length: %3\r\nConnection: close\r\n\r\n")
                                 .arg(resp.status)
                                 .arg(reason)
                                 .arg(resp.body.size())
                                 .toLatin1()
                             + resp.body);
                    s->disconnectFromHost();
                });
            }
        });
    }

    QString urlFor(const QString& path) const
    {
        return QString("http://127.0.0.1:%1%2").arg(server.serverPort()).arg(path);
    }
};

QByteArray readAll(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QString writeTempFile(const QDir& dir, const QString& relPath, const QByteArray& content)
{
    const QString path = dir.filePath(relPath);
    CHECK(QDir().mkpath(QFileInfo(path).absolutePath()));
    QFile f(path);
    if (!CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate))) return {};
    CHECK_EQ(f.write(content), qint64(content.size()));
    f.close();
    return path;
}

ArchiveData loadArchive(const QString& path)
{
    ArchiveData out;
    out.path = path;
    out.bytes = readAll(path);
    out.sha256 = QCryptographicHash::hash(out.bytes, QCryptographicHash::Sha256).toHex();
    return out;
}

// GitHub release archive layout: onnxruntime-<os>-x64-1.20.1/lib/<lib>, <provider>, plus LICENSE & ThirdPartyNotices.txt
// beside lib/ and *.pdb/*.lib inside lib/ (which unpack must strip).
ArchiveData makeGitHubArchive(const QDir& tmp, const QString& archiveName, const QByteArray& libContent,
                              const QByteArray& providerContent)
{
    const QString outPath = tmp.filePath(archiveName);
#ifdef Q_OS_WIN
    QDir src(tmp.filePath("gh-src"));
    src.removeRecursively();
    const QString libFile = writeTempFile(src, "lib", libContent);
    const QString provFile = writeTempFile(src, "provider", providerContent);
    const QString pdbFile = writeTempFile(src, "pdb", "debug-symbols");
    const QString impFile = writeTempFile(src, "imp", "import-lib");
    const QString licFile = writeTempFile(src, "lic", "MIT");
    const QString noticesFile = writeTempFile(src, "notices", "ThirdParty");
    const QVector<Zip::Source> files{
        {kGitHubDir + "/lib/" + kLibrary, libFile},
        {kGitHubDir + "/lib/" + kProvider, provFile},
        {kGitHubDir + "/lib/onnxruntime.pdb", pdbFile},
        {kGitHubDir + "/lib/onnxruntime.lib", impFile},
        {kGitHubDir + "/LICENSE", licFile},
        {kGitHubDir + "/ThirdPartyNotices.txt", noticesFile},
    };
    CHECK(Zip::write(outPath, files));
#else
    const QString stagePath = tmp.filePath("gh-stage");
    QDir(stagePath).removeRecursively();
    const QDir stage(stagePath);
    const QString versioned = kLibrary + ".1.20.1";
    writeTempFile(stage, kGitHubDir + "/lib/" + versioned, libContent);
    // Match the real Linux GitHub tarball: libonnxruntime.so is a relative symlink to libonnxruntime.so.1.20.1
    CHECK(QFile::link(versioned, stage.filePath(kGitHubDir + "/lib/" + kLibrary)));
    writeTempFile(stage, kGitHubDir + "/lib/" + kProvider, providerContent);
    writeTempFile(stage, kGitHubDir + "/lib/onnxruntime.pdb", "debug-symbols");
    writeTempFile(stage, kGitHubDir + "/lib/onnxruntime.lib", "import-lib");
    writeTempFile(stage, kGitHubDir + "/LICENSE", "MIT");
    writeTempFile(stage, kGitHubDir + "/ThirdPartyNotices.txt", "ThirdParty");
    QProcess tar;
    tar.start("tar", {"-czf", outPath, "-C", stagePath, kGitHubDir});
    CHECK(tar.waitForFinished(20000) && tar.exitStatus() == QProcess::NormalExit && tar.exitCode() == 0);
#endif
    return loadArchive(outPath);
}

// NuGet package layout: runtimes/<os>-x64/native/<lib> + <provider> alongside another arch, LICENSE & ThirdPartyNotices.txt at root
ArchiveData makeNugetArchive(const QDir& tmp, const QString& archiveName, const QByteArray& libContent,
                             const QByteArray& providerContent)
{
    QDir src(tmp.filePath("nuget-src"));
    src.removeRecursively();
    const QString libFile = writeTempFile(src, "lib", libContent);
    const QString provFile = writeTempFile(src, "provider", providerContent);
    const QString otherFile = writeTempFile(src, "other", "wrong-arch");
    const QString licFile = writeTempFile(src, "lic", "MIT");
    const QString noticesFile = writeTempFile(src, "notices", "ThirdParty");
    const QString outPath = tmp.filePath(archiveName);
    const QVector<Zip::Source> files{
        {"runtimes/win-arm64/native/" + kLibrary, otherFile},
        {kNugetPrefix + kLibrary, libFile},
        {kNugetPrefix + kProvider, provFile},
        {"LICENSE", licFile},
        {"ThirdPartyNotices.txt", noticesFile},
    };
    CHECK(Zip::write(outPath, files));
    return loadArchive(outPath);
}

InstallResult runInstallWith(Extensions::Installer& installer, const Extensions::Item& item)
{
    InstallResult res;
    QEventLoop loop;
    const auto c1 = QObject::connect(&installer, &Extensions::Installer::progress, &loop,
                                     [&](qint64 received, qint64 total) {
                                         ++res.progressCalls;
                                         res.lastReceived = received;
                                         res.lastTotal = total;
                                     });
    const auto c2 = QObject::connect(&installer, &Extensions::Installer::finished, &loop,
                                     [&](bool ok, const QString& message) {
                                         res.ok = ok;
                                         res.message = message;
                                         loop.quit();
                                     });
    QString startError;
    if (!installer.start(item, &startError)) {
        QObject::disconnect(c1);
        QObject::disconnect(c2);
        res.message = startError;
        return res;
    }
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    loop.exec();
    QObject::disconnect(c1);
    QObject::disconnect(c2);
    return res;
}

InstallResult runInstall(const Extensions::Item& item)
{
    Extensions::Installer installer;
    return runInstallWith(installer, item);
}

void checkInstalledRuntime(const QByteArray& expectedLib, const QByteArray& expectedProvider)
{
    const QString libPath = Extensions::onnxRuntimeLibrary();
    if (!CHECK(!libPath.isEmpty())) return;
    CHECK_EQ(readAll(libPath), expectedLib);
    const QDir dir = QFileInfo(libPath).dir();
    CHECK_EQ(QDir::cleanPath(dir.absolutePath()),
             QDir::cleanPath(QDir(Extensions::rootDir()).filePath("onnxruntime/lib")));
    CHECK_EQ(readAll(dir.filePath(kProvider)), expectedProvider);
    CHECK(QFileInfo(dir.filePath("LICENSE")).isFile());
    CHECK(QFileInfo(dir.filePath("ThirdPartyNotices.txt")).isFile());
    CHECK(!QFileInfo::exists(dir.filePath("onnxruntime.pdb")));
    CHECK(!QFileInfo::exists(dir.filePath("onnxruntime.lib")));
    // No leftover .part files in extensions/onnxruntime
    CHECK(QDir(QDir(Extensions::rootDir()).filePath("onnxruntime")).entryList({"*.part"}, QDir::Files).isEmpty());
}

void testCatalogEntry()
{
    const Extensions::Item* ort = Extensions::find("onnxruntime");
#if defined(Q_OS_WIN) && defined(Q_PROCESSOR_X86_64)
    if (CHECK(ort != nullptr)) {
        CHECK(ort->kind == Extensions::Kind::Runtime);
        CHECK_EQ(ort->url, QString("https://github.com/microsoft/onnxruntime/releases/download/v1.20.1/"
                                   "onnxruntime-win-x64-1.20.1.zip"));
        CHECK_EQ(ort->fileName, QString("onnxruntime-win-x64-1.20.1.zip"));
        CHECK_EQ(ort->sha256, QByteArray("78d447051e48bd2e1e778bba378bec4ece11191c9e538cf7b2c4a4565e8f5581"));
        CHECK_EQ(ort->size, qint64(65585496));
    }
#elif defined(Q_OS_LINUX) && defined(Q_PROCESSOR_X86_64)
    if (CHECK(ort != nullptr)) {
        CHECK(ort->kind == Extensions::Kind::Runtime);
        CHECK_EQ(ort->url, QString("https://github.com/microsoft/onnxruntime/releases/download/v1.20.1/"
                                   "onnxruntime-linux-x64-1.20.1.tgz"));
        CHECK_EQ(ort->fileName, QString("onnxruntime-linux-x64-1.20.1.tgz"));
        CHECK_EQ(ort->sha256, QByteArray("67db4dc1561f1e3fd42e619575c82c601ef89849afc7ea85a003abbac1a1a105"));
        CHECK_EQ(ort->size, qint64(6191581));
    }
#endif
#if (defined(Q_OS_WIN) || defined(Q_OS_LINUX)) && defined(Q_PROCESSOR_X86_64)
    if (ort) {
        CHECK_EQ(ort->fallback.url, QString("https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/1.20.1/"
                                            "microsoft.ml.onnxruntime.1.20.1.nupkg"));
        CHECK_EQ(ort->fallback.fileName, QString("microsoft.ml.onnxruntime.1.20.1.nupkg"));
        CHECK_EQ(ort->fallback.sha256,
                 QByteArray("9c32108e9a1c78b090a95c2a219f244dd5f067d4caf68fb0f967103f3f20839c"));
        CHECK_EQ(ort->fallback.size, qint64(108611147));
    }
#endif
    // Every catalog item with a fallback pins URL, SHA-256, size and file name
    for (const Extensions::Item& i : Extensions::catalog()) {
        if (!i.fallback.url.isEmpty()) {
            CHECK(i.fallback.url.startsWith("https://"));
            CHECK_EQ(i.fallback.sha256.size(), 64);
            CHECK(i.fallback.size > 0);
            CHECK(!i.fallback.fileName.isEmpty());
        }
    }
}

void testFallbackFlows(LocalServer& srv, const QDir& tmp)
{
    const Extensions::Item* runtime = Extensions::find("onnxruntime");
    if (!runtime) return;

    const ArchiveData gh = makeGitHubArchive(tmp, runtime->fileName, "github-lib", "github-provider");
    const ArchiveData nuget = makeNugetArchive(tmp, runtime->fallback.fileName, "nuget-lib", "nuget-provider");
    if (!CHECK(!gh.bytes.isEmpty() && !nuget.bytes.isEmpty())) return;

    const auto makeItem = [&](const QString& primaryUrl, const QString& fallbackUrl) {
        Extensions::Item item = *runtime;
        item.url = primaryUrl;
        item.size = gh.bytes.size();
        item.sha256 = gh.sha256;
        item.fallback.url = fallbackUrl;
        item.fallback.size = nuget.bytes.size();
        item.fallback.sha256 = nuget.sha256;
        return item;
    };

    // 1. Primary succeeds -> GitHub archive installed, fallback NEVER fetched
    {
        srv.requested.clear();
        const QString pPath = "/ok/" + runtime->fileName;
        const QString fPath = "/ok/" + runtime->fallback.fileName;
        srv.routes[pPath] = {200, gh.bytes};
        srv.routes[fPath] = {200, nuget.bytes};
        const InstallResult r = runInstall(makeItem(srv.urlFor(pPath), srv.urlFor(fPath)));
        CHECK(r.ok);
        CHECK(r.message.isEmpty());
        CHECK_EQ(srv.requested, QStringList{pPath});
        CHECK(Extensions::isInstalled(*runtime));
        checkInstalledRuntime("github-lib", "github-provider");
        CHECK(Extensions::remove(*runtime));
    }

    // 2. Primary returns HTTP 404 -> automatic fallback to NuGet, progress continues, library found in same folder
    {
        srv.requested.clear();
        const QString pPath = "/missing/" + runtime->fileName;
        const QString fPath = "/fallback-404/" + runtime->fallback.fileName;
        srv.routes.remove(pPath); // 404
        srv.routes[fPath] = {200, nuget.bytes};
        const InstallResult r = runInstall(makeItem(srv.urlFor(pPath), srv.urlFor(fPath)));
        CHECK(r.ok);
        CHECK(r.message.isEmpty()); // source choice is only logged, not in the user message
        CHECK(r.progressCalls > 0);
        CHECK_EQ(r.lastTotal, qint64(nuget.bytes.size()));
        CHECK_EQ(srv.requested, (QStringList{pPath, fPath}));
        CHECK(Extensions::isInstalled(*runtime));
        checkInstalledRuntime("nuget-lib", "nuget-provider");
        CHECK(Extensions::remove(*runtime));
    }

    // 3. Primary has wrong checksum (same length, corrupted byte) -> automatic fallback to NuGet
    {
        srv.requested.clear();
        const QString pPath = "/bad-sha/" + runtime->fileName;
        const QString fPath = "/fallback-sha/" + runtime->fallback.fileName;
        QByteArray bad = gh.bytes;
        bad[0] = char(bad[0] ^ 0x55);
        srv.routes[pPath] = {200, bad};
        srv.routes[fPath] = {200, nuget.bytes};
        const InstallResult r = runInstall(makeItem(srv.urlFor(pPath), srv.urlFor(fPath)));
        CHECK(r.ok);
        CHECK(r.message.isEmpty());
        CHECK_EQ(srv.requested, (QStringList{pPath, fPath}));
        checkInstalledRuntime("nuget-lib", "nuget-provider");
        CHECK(Extensions::remove(*runtime));
    }

    // 4. Primary has wrong size (truncated download) -> automatic fallback to NuGet
    {
        srv.requested.clear();
        const QString pPath = "/short/" + runtime->fileName;
        const QString fPath = "/fallback-short/" + runtime->fallback.fileName;
        srv.routes[pPath] = {200, gh.bytes.left(gh.bytes.size() / 2)};
        srv.routes[fPath] = {200, nuget.bytes};
        const InstallResult r = runInstall(makeItem(srv.urlFor(pPath), srv.urlFor(fPath)));
        CHECK(r.ok);
        CHECK_EQ(srv.requested, (QStringList{pPath, fPath}));
        checkInstalledRuntime("nuget-lib", "nuget-provider");
        CHECK(Extensions::remove(*runtime));
    }

    // 5. Primary is a missing local file:// URL -> automatic fallback to local file:// NuGet
    {
        const QString missingUrl = QUrl::fromLocalFile(tmp.filePath("does-not-exist-" + runtime->fileName)).toString();
        const QString nugetUrl = QUrl::fromLocalFile(nuget.path).toString();
        const InstallResult r = runInstall(makeItem(missingUrl, nugetUrl));
        CHECK(r.ok);
        checkInstalledRuntime("nuget-lib", "nuget-provider");
    }

    // 6. Both fail (HTTP 404 + HTTP 500) -> clear error naming both, previous install preserved
    {
        srv.requested.clear();
        const QString pPath = "/both-fail-1/" + runtime->fileName;
        const QString fPath = "/both-fail-2/" + runtime->fallback.fileName;
        srv.routes.remove(pPath);
        srv.routes[fPath] = {500, "server error"};
        const Extensions::Item item = makeItem(srv.urlFor(pPath), srv.urlFor(fPath));
        const InstallResult r = runInstall(item);
        CHECK(!r.ok);
        CHECK(r.message.contains(item.url));
        CHECK(r.message.contains(item.fallback.url));
        CHECK_EQ(srv.requested, (QStringList{pPath, fPath}));
        // Existing install from step 5 survived untouched, no leftover .part files
        checkInstalledRuntime("nuget-lib", "nuget-provider");
    }

    // 7. Both fail (wrong checksum + missing local file) -> clear error naming both
    {
        srv.requested.clear();
        const QString pPath = "/bad-sha-2/" + runtime->fileName;
        QByteArray bad = gh.bytes;
        bad[0] = char(bad[0] ^ 0xAA);
        srv.routes[pPath] = {200, bad};
        const QString missingFallback = QUrl::fromLocalFile(tmp.filePath("no-fallback.nupkg")).toString();
        const Extensions::Item item = makeItem(srv.urlFor(pPath), missingFallback);
        const InstallResult r = runInstall(item);
        CHECK(!r.ok);
        CHECK(r.message.contains(item.url));
        CHECK(r.message.contains(item.fallback.url));
        checkInstalledRuntime("nuget-lib", "nuget-provider");
        CHECK(Extensions::remove(*runtime));
    }

    // 8. Reusing the same Installer after a fallback resets fallback state for the next install
    {
        Extensions::Installer installer;
        const QString missPath = "/reuse-miss/" + runtime->fileName;
        const QString okPath = "/reuse-ok/" + runtime->fileName;
        const QString fbPath = "/reuse-fb/" + runtime->fallback.fileName;
        srv.routes.remove(missPath);
        srv.routes[okPath] = {200, gh.bytes};
        srv.routes[fbPath] = {200, nuget.bytes};

        srv.requested.clear();
        const InstallResult first = runInstallWith(installer, makeItem(srv.urlFor(missPath), srv.urlFor(fbPath)));
        CHECK(first.ok);
        CHECK_EQ(srv.requested, (QStringList{missPath, fbPath}));
        checkInstalledRuntime("nuget-lib", "nuget-provider");

        srv.requested.clear();
        const InstallResult second = runInstallWith(installer, makeItem(srv.urlFor(okPath), srv.urlFor(fbPath)));
        CHECK(second.ok);
        CHECK_EQ(srv.requested, QStringList{okPath}); // primary used, fallback not fetched
        checkInstalledRuntime("github-lib", "github-provider");
        CHECK(Extensions::remove(*runtime));
    }

    // 9. Cancelling during primary does NOT trigger fallback
    {
        Extensions::Installer installer;
        const QString holdPath = "/cancel-hold/" + runtime->fileName;
        const QString fbPath = "/cancel-fb/" + runtime->fallback.fileName;
        srv.holdPaths.insert(holdPath);
        srv.routes[fbPath] = {200, nuget.bytes};
        srv.requested.clear();
        srv.onRequest = [&](const QString& path) {
            if (path == holdPath) installer.cancel();
        };
        const InstallResult r = runInstallWith(installer, makeItem(srv.urlFor(holdPath), srv.urlFor(fbPath)));
        srv.onRequest = {};
        srv.holdPaths.remove(holdPath);
        CHECK(!r.ok);
        CHECK_EQ(r.message, T("Abgebrochen"));
        CHECK_EQ(srv.requested, QStringList{holdPath});
        CHECK(!Extensions::isInstalled(*runtime));
        CHECK(QDir(QDir(Extensions::rootDir()).filePath("onnxruntime")).entryList({"*.part"}, QDir::Files).isEmpty());
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("extension-fallback");
    Check::initEngine();
    QNetworkProxyFactory::setUseSystemConfiguration(false); // local server only, never a proxy
    QDir(Extensions::rootDir()).removeRecursively();
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    testCatalogEntry();
    LocalServer srv;
    if (CHECK(srv.server.isListening())) testFallbackFlows(srv, QDir(tmp.path()));
    QDir(Extensions::rootDir()).removeRecursively();
    return Check::result();
}
