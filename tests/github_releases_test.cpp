#ifdef _WIN32
#include "loopback_http_server.hpp"
#endif
#include "github_releases.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUrlQuery>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <thread>

using namespace plugin_runtime;
using namespace plugin_runtime::github;

namespace {
void check(bool condition, const char* message)
{
    if (condition) return;
    std::cerr << message << '\n';
    std::exit(1);
}

const QByteArray contents = "PluginRuntime test package";
const QString sha256 = QString::fromLatin1(QCryptographicHash::hash(contents, QCryptographicHash::Sha256).toHex());
const QString repository = QStringLiteral("https://github.com/Example/Plugin");

QJsonObject asset(const QString& tag, const QString& name)
{
    return {{"name", name}, {"state", "uploaded"}, {"size", contents.size()},
            {"digest", QStringLiteral("sha256:") + sha256},
            {"browser_download_url", repository + QStringLiteral("/releases/download/") + tag + '/' + name}};
}

QJsonObject release(const QString& tag, QJsonArray assets, bool prerelease = false)
{
    return {{"tag_name", tag}, {"draft", false}, {"prerelease", prerelease}, {"immutable", true},
        {"assets", std::move(assets)}};
}

class FakeGitHub {
public:
    std::vector<QUrl> urls;
    QUrl assetRedirect{QStringLiteral("https://release-assets.githubusercontent.com/test?signature=example")};
    QByteArray payload = contents;
    QString reportedRepository = QStringLiteral("Example/Plugin");
    bool privateRepository = false;
    int repositoryStatus = 200;
    QJsonValue stargazers = 137;
    QJsonArray publishedReleases;
    QHash<QString, QByteArray> descriptorBodies;

    HttpGet transport()
    {
        return [this](const QUrl& url, const QByteArray& accept, qint64, const Cancelled&,
                      const Receive& receive, const QByteArray&) -> Result<HttpResponse> {
            urls.push_back(url);
            const auto path = url.path();
            if (url.host() == QStringLiteral("github.com")) {
                check(accept == "application/octet-stream", "assets must request binary bytes");
                if (path.endsWith(QStringLiteral("/plugin-release.json")) || path.endsWith(QStringLiteral("/release-record"))) {
                    const auto tag = path.section(QLatin1Char('/'), -2, -2);
                    return Result<HttpResponse>::success({302,
                        QUrl(QStringLiteral("https://release-assets.githubusercontent.com/descriptor/") + tag), {}});
                }
                return Result<HttpResponse>::success({302, assetRedirect, {}});
            }
            if (url.host() == QStringLiteral("release-assets.githubusercontent.com")) {
                if (path.startsWith(QStringLiteral("/descriptor/"))) {
                    const auto delivered = receive(descriptorBodies.value(path.section(QLatin1Char('/'), -1)));
                    return delivered.hasValue() ? Result<HttpResponse>::success({200, {}, {}}) :
                                                 Result<HttpResponse>::failure(delivered.error());
                }
                const auto first = receive(payload.left(3));
                if (!first.hasValue()) return Result<HttpResponse>::failure(first.error());
                const auto rest = receive(payload.mid(3));
                if (!rest.hasValue()) return Result<HttpResponse>::failure(rest.error());
                return Result<HttpResponse>::success({200, {}, {}});
            }
            check(url.host() == QStringLiteral("api.github.com"), "unexpected host contacted");
            check(accept == "application/vnd.github+json", "metadata must request GitHub JSON");
            if (path == QStringLiteral("/repos/Example/Plugin")) {
                if (repositoryStatus != 200) return Result<HttpResponse>::success({repositoryStatus, {}, {}, 17});
                return respond(receive, QJsonDocument(QJsonObject{{"id", 42}, {"private", privateRepository},
                    {"full_name", reportedRepository}, {"stargazers_count", stargazers}}));
            }
            if (!publishedReleases.isEmpty()) {
                if (path == QStringLiteral("/repos/Example/Plugin/releases"))
                    return respond(receive, QJsonDocument(publishedReleases));
                for (const auto release : publishedReleases) {
                    if (path.endsWith(QLatin1Char('/') + release.toObject().value("tag_name").toString()))
                        return respond(receive, QJsonDocument(release.toObject()));
                }
                return Result<HttpResponse>::success({404, {}, {}});
            }

            const auto recent = QStringLiteral("v1.10.0");
            const auto old = QStringLiteral("v1.2.0");
            const auto preview = QStringLiteral("v2.0.0");
            auto wrongDigest = asset(recent, QStringLiteral("unsigned.pluginpkg"));
            wrongDigest.remove("digest");
            auto wrongOrigin = asset(recent, QStringLiteral("wrong-origin.pluginpkg"));
            wrongOrigin.insert("browser_download_url", QStringLiteral("https://example.com/wrong-origin.pluginpkg"));
            const QJsonArray files{asset(recent, QStringLiteral("plugin.pluginpkg")),
                asset(recent, QStringLiteral("plugin-linux-x64.pluginpkg")),
                asset(recent, QStringLiteral("plugin-windows-x64.pluginpkg")),
                asset(recent, QStringLiteral("other-asset")), wrongDigest, wrongOrigin};
            if (path == QStringLiteral("/repos/Example/Plugin/releases/tags/v1.10.0") ||
                path == QStringLiteral("/repos/Example/Plugin/releases/latest"))
                return respond(receive, QJsonDocument(release(recent, files)));
            if (path == QStringLiteral("/repos/Example/Plugin/releases")) {
                if (QUrlQuery(url).queryItemValue(QStringLiteral("page")) == QStringLiteral("2"))
                    return respond(receive, QJsonDocument(QJsonArray{release(recent, files)}));
                return respond(receive, QJsonDocument(QJsonArray{
                    release(old, {asset(old, QStringLiteral("plugin.pluginpkg"))}),
                    release(preview, {asset(preview, QStringLiteral("plugin.pluginpkg"))}, true)}),
                    "<https://api.github.com/repos/Example/Plugin/releases?page=2>; rel=\"next\"");
            }
            return Result<HttpResponse>::success({404, {}, {}});
        };
    }

private:
    static Result<HttpResponse> respond(const Receive& receive, const QJsonDocument& json, QByteArray links = {})
    {
        const auto delivered = receive(json.toJson(QJsonDocument::Compact));
        return delivered.hasValue() ? Result<HttpResponse>::success({200, {}, std::move(links)}) :
                                     Result<HttpResponse>::failure(delivered.error());
    }
};

QJsonObject describedRelease(FakeGitHub& server, const QString& version, const QString& workbenchVersion,
                             const QString& workbenchContract, QString assetHash = sha256,
                             const QString& platform = QStringLiteral("windows-x64"), bool immutable = true)
{
    const auto tag = QLatin1Char('v') + version;
    const auto name = QStringLiteral("plugin-windows-x64.pluginpkg");
    const QJsonObject metadata{{"schemaVersion", 1}, {"moduleId", "org.example.plugin"}, {"version", version},
        {"workbenchVersion", workbenchVersion}, {"workbenchContract", workbenchContract}, {"platform", platform},
        {"asset", QJsonObject{{"name", name}, {"sha256", std::move(assetHash)}}}};
    const auto bytes = QJsonDocument(metadata).toJson(QJsonDocument::Compact);
    server.descriptorBodies.insert(tag, bytes);
    auto descriptor = asset(tag, QStringLiteral("plugin-release.json"));
    descriptor.insert("size", bytes.size());
    descriptor.insert("digest", QStringLiteral("sha256:") +
        QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()));
    auto value = release(tag, {asset(tag, QStringLiteral("other.pluginpkg")), asset(tag, name), descriptor});
    value.insert("immutable", immutable);
    return value;
}

void compatibility()
{
    FakeGitHub server;
    server.publishedReleases = {
        describedRelease(server, "5.0.0", "0.3.1", "1", sha256, "windows-x64", false),
        release("v4.9.0", {asset("v4.9.0", "legacy.pluginpkg")}),
        describedRelease(server, "4.0.0", "0.4.0", "1"),
        describedRelease(server, "3.9.0", "0.3.1", "1", sha256, "linux-x64"),
        describedRelease(server, "3.8.0", "0.3.1", "2"),
        describedRelease(server, "3.7.0", "0.3.1", "1", QString(64, QLatin1Char('0'))),
        describedRelease(server, "3.6.0", "0.3.1", "1"),
        describedRelease(server, "2.0.0", "0.3.1", "1"),
        describedRelease(server, "1.8.0", "0.3.0", "1", sha256, "any"),
        describedRelease(server, "1.7.0", "0.3.1", "2", sha256, "any")};
    server.descriptorBodies[QStringLiteral("v3.6.0")].replace("org.example", "bad.example");

    const Releases releases(server.transport());
    ReleaseQuery query{repository, QStringLiteral("1.0.0"), 42, ReleaseKind::Plugin,
        QStringLiteral("org.example.plugin"), QStringLiteral("1"), true, true};
    const auto resolved = releases.resolve(query);
    check(resolved.hasValue() && resolved.value() && resolved.value()->version == QStringLiteral("4.0.0") &&
          resolved.value()->name == QStringLiteral("plugin-windows-x64.pluginpkg") &&
          resolved.value()->moduleId == query.moduleId && resolved.value()->workbenchVersion == QStringLiteral("0.4.0") &&
          resolved.value()->workbenchContract == query.workbenchContract,
          "choose the newest immutable, compatible release with a matching asset and descriptor digest");
    for (const auto& url : server.urls)
        check(!url.path().contains("/v1.8.0") && !url.path().contains("/v5.0.0"),
              "stop after finding the newest compatible release; avoid fetching mutable descriptors");

    const auto all = releases.candidates(query);
    check(all.hasValue() && all.value().size() == 3 && all.value().back().platform == QStringLiteral("any"),
          "both native and data-only descriptors may cross product versions while retaining the contract");
    query.requireNative = true;
    const auto nativeOnly = releases.candidates(query);
    check(nativeOnly.hasValue() && nativeOnly.value().size() == 2 &&
          nativeOnly.value().front().platform == QStringLiteral("windows-x64"),
          "bundled checks require native platform and exact Workbench contract");
    query.requireNative = false;

    query.moduleId = QStringLiteral("org.example.other");
    const auto wrongIdentity = releases.resolve(query);
    check(wrongIdentity.hasValue() && !wrongIdentity.value(), "a descriptor cannot change the selected module");

    query.moduleId = QStringLiteral("org.example.plugin");
    query.link = repository + QStringLiteral("/releases/download/v4.9.0/legacy.pluginpkg");
    const auto required = releases.resolve(query);
    check(required.hasValue() && !required.value(), "an explicit request cannot bypass a required descriptor");
    query.requireDescriptor = false;
    const auto legacy = releases.resolve(query);
    check(legacy.hasValue() && legacy.value() && legacy.value()->moduleId.isEmpty(),
          "direct links to an older release still allow actual package preflight");
    query.link = repository + QStringLiteral("/releases/tag/v4.9.0");
    const auto automatic = releases.resolve(query);
    check(automatic.hasValue() && !automatic.value(), "automatic plugin checks require a compatibility descriptor");

    server.repositoryStatus = 429;
    const auto throttled = Releases(server.transport()).resolve(query);
    check(!throttled.hasValue() && throttled.error().code == ErrorCode::ConfigIo,
          "rate limits are reported without retrying the request");
}
void downloadTimeouts(const ReleaseAsset& installer)
{
    using Reply = Result<HttpResponse>;
    QTemporaryDir stage;
    check(stage.isValid(), "create installer staging directory");
    const auto path = stage.filePath("installer.exe");
    auto timeout = makeError(ErrorCode::ConfigIo, "fixture");
    timeout.phase = requestTimeoutPhase;
    int attempts = 0;
    QUrl location;
    const Releases client([&](const QUrl& url, const auto&, auto, const auto&, const Receive& receive,
                              const auto&, const QByteArray& bearer) {
        check(bearer.isEmpty(), "asset retries cannot carry the API credential");
        if (url == installer.url) {
            if (++attempts == 1) return Reply::failure(timeout);
            location = QUrl(QStringLiteral("https://release-assets.githubusercontent.com/%1").arg(attempts));
            return Reply::success({302, location});
        }
        check(url == location, "follow the fresh redirect on each attempt");
        if (attempts == 2) {
            check(receive("bad").hasValue(), "stage partial bytes from a stalled CDN");
            return Reply::failure(timeout);
        }
        check(receive(contents).hasValue(), "write a fresh complete response");
        return Reply::success({200});
    }, {});
    std::vector<qint64> progress;
    const auto account = client.withCredentials("fixture", 42);
    const auto recovered = account->download(installer, path, 1024, {}, [&](qint64 bytes, qint64) {
        progress.push_back(bytes);
    });
    QFile file(path);
    check(recovered.hasValue() && attempts == 3 && file.open(QIODevice::ReadOnly) && file.readAll() == contents,
          "retry before headers and after a partial response with a fresh file and digest");
    file.close();
    check(progress == std::vector<qint64>{0, 0, 3, 0, contents.size()}, "reset byte progress on retry");

    bool cancel = false;
    attempts = 0;
    const Releases stalled([&](const auto&, const auto&, auto, const auto&, const Receive& receive, const auto&) {
        ++attempts;
        check(receive("bad").hasValue(), "stage incomplete response");
        return Reply::failure(timeout);
    });
    const auto exhausted = stalled.download(installer, path, 1024);
    check(!exhausted.hasValue() && exhausted.error().phase == requestTimeoutPhase && attempts == 3 &&
          file.open(QIODevice::ReadOnly) && file.readAll() == contents, "timeouts preserve the previous verified file");
    file.close();
    check(file.remove(), "clear the previous destination");
    attempts = 0;
    const auto cancelled = stalled.download(installer, path, 1024, [&] { return cancel; },
        [&](qint64 bytes, qint64) { cancel = bytes > 0; });
    check(!cancelled.hasValue() && cancelled.error().code == ErrorCode::OperationCancelled &&
          attempts == 1 && !file.exists(), "cancellation wins a timeout race without retrying");

    attempts = 0;
    const Releases failed([&](const auto&, const auto&, auto, const auto&, const auto&, const auto&) {
        ++attempts;
        return Reply::failure(makeError(ErrorCode::ConfigIo, "Could not connect to GitHub. (12002)"));
    });
    check(!failed.download(installer, path, 1024).hasValue() && attempts == 1 && !file.exists(),
          "ordinary I/O errors are terminal even when the text contains a timeout number");
    attempts = 0;
    const Releases invalid([&](const auto&, const auto&, auto, const auto&, const Receive& receive, const auto&) {
        ++attempts;
        check(receive(QByteArray(contents.size(), 'x')).hasValue(), "stage a wrong digest");
        return Reply::success({200});
    });
    check(!invalid.download(installer, path, 1024).hasValue() && attempts == 1 && !file.exists(),
          "digest failures must not retry or publish the installer");
}

void platformUpdates()
{
    const QString tag = QStringLiteral("v1.10.0");
    const QString product = QStringLiteral("a737a890-efad-457a-9955-47b9a18ded4e");
    const QJsonObject identity{{"schemaVersion", 1}, {"productId", product}, {"version", "1.10.0"},
        {"platform", "windows-x64"}, {"kind", "installer"},
        {"asset", QJsonObject{{"size", contents.size()}, {"sha256", sha256}}}};
    ReleaseQuery query{repository, "1.0.0", 42, ReleaseKind::Platform};
    query.productId = product;
    auto file = asset(tag, QStringLiteral("Desk setup"));
    file["browser_download_url"] = repository + "/releases/download/" + tag + "/Desk%20setup";
    const auto fixture = [&](FakeGitHub& server, const QJsonObject& declaration) {
        const auto bytes = QJsonDocument(declaration).toJson(QJsonDocument::Compact);
        server.descriptorBodies.insert(tag, bytes);
        auto metadata = asset(tag, QStringLiteral("release-record"));
        metadata["content_type"] = QStringLiteral("application/vnd.plugin-runtime.platform-release+json");
        metadata["size"] = bytes.size();
        metadata["digest"] = QStringLiteral("sha256:") +
            QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        return metadata;
    };
    FakeGitHub server;
    const auto manifest = fixture(server, identity);
    server.publishedReleases = {release(tag, {file, manifest})};
    const Releases client(server.transport());
    const auto found = client.resolve(query);
    check(found.hasValue() && found.value() && found.value()->name == file["name"].toString() &&
          found.value()->sha256 == sha256 && found.value()->version == "1.10.0",
          "resolve renamed installer and manifest by verified release identity");
    QTemporaryDir directory;
    const auto path = directory.filePath("installer.exe");
    downloadTimeouts(*found.value());
    check(client.download(*found.value(), path, 1024).hasValue(), "download an extensionless installer");
    QFile saved(path);
    check(saved.open(QIODevice::ReadOnly) && saved.readAll() == contents, "commit only the declared bytes");

    const auto skipped = [&](const QJsonObject& record) {
        server.publishedReleases = {record};
        const auto found = Releases(server.transport()).resolve(query);
        return found.hasValue() && !found.value();
    };
    auto impostor = asset(tag, QStringLiteral("Brand-1.10.0-windows-x64-setup.exe"));
    check(skipped(release(tag, {impostor})), "product-style filenames alone cannot identify a release");
    check(skipped(release(tag, {manifest, file, impostor})), "two matching assets are ambiguous");
    check(skipped(release(tag, {manifest, manifest, file})), "two typed manifests are ambiguous");
    auto wrongType = manifest;
    wrongType["content_type"] = QStringLiteral("application/json");
    check(skipped(release(tag, {wrongType, file})), "discover manifests only by registered media type");
    auto foreign = file;
    foreign["browser_download_url"] = QStringLiteral("https://github.com/Other/Plugin/releases/download/") + tag + "/Desk%20setup";
    check(skipped(release(tag, {manifest, foreign})), "the installer must come from the same release");
    check(skipped(release(tag, {manifest, file, foreign})), "multiple matching uploaded attachments cannot be disambiguated by origin");
    auto mutableRelease = release(tag, {manifest, file});
    mutableRelease["immutable"] = false;
    check(skipped(mutableRelease), "a mutable release is ineligible");
    server.descriptorBodies[tag].append(' ');
    check(skipped(release(tag, {manifest, file})), "verify the manifest bytes before interpreting them");
    for (const auto& field : {"schemaVersion", "productId", "version", "platform", "kind"}) {
        auto wrong = identity;
        wrong[field] = QStringLiteral("other");
        check(skipped(release(tag, {fixture(server, wrong), impostor})), "all product manifest identity fields must match");
    }
    for (const auto& field : {"size", "sha256"}) {
        auto wrong = identity;
        auto declared = wrong["asset"].toObject();
        declared[field] = QString::fromLatin1(field) == "size" ? QJsonValue(contents.size() + 1) :
            QJsonValue(QString(64, QLatin1Char('0')));
        wrong["asset"] = declared;
        check(skipped(release(tag, {fixture(server, wrong), file})), "both release asset size and digest must match");
    }
}

void metadataCache()
{
    FakeGitHub server;
    const auto fixture = server.transport();
    QByteArray expectedValidator;
    QByteArray etag = R"("release-1")";
    const auto exactLink = repository + QStringLiteral("/releases/tag/v1.10.0");
    const ReleaseQuery query{exactLink, {}, 42};
    qint64 now = 1000;
    int releaseStatus = 200;
    int releaseRequests = 0;
    const Releases releases([&](const auto& url, const auto& accept, auto limit, const auto& cancel,
                                 const auto& receive, const QByteArray& validator) -> Result<HttpResponse> {
        if (!url.path().endsWith(QStringLiteral("/tags/v1.10.0")))
            return fixture(url, accept, limit, cancel, receive, validator);
        ++releaseRequests;
        check(validator == expectedValidator, "metadata must send only a cached validator for its own URI");
        if (releaseStatus != 200) {
            HttpResponse response;
            response.status = releaseStatus;
            response.etag = etag;
            return Result<HttpResponse>::success(std::move(response));
        }
        auto response = fixture(url, accept, limit, cancel, receive, validator);
        if (response.hasValue()) response.value().etag = etag;
        return response;
    }, [&] { return now; });

    const auto initial = releases.resolve(query);
    check(initial.hasValue() && initial.value(), "load the original validated release metadata");
    check(releases.resolve(query).hasValue() && releaseRequests == 1 && server.urls.size() == 2,
          "reuse fresh repository and release metadata across identical lookups");
    check(!releases.resolve({exactLink, {}, 43}).hasValue() && releaseRequests == 1,
          "validate the queried source identity even when REST metadata is fresh");

    now += 31000;
    expectedValidator = etag;
    releaseStatus = 304;
    const auto revalidated = releases.resolve(query);
    check(revalidated.hasValue() && revalidated.value() && revalidated.value()->sha256 == sha256 && releaseRequests == 2,
          "a matching 304 revalidates the previous payload");

    now += 31000;
    const auto newHash = QString(64, QLatin1Char('7'));
    const auto tag = QStringLiteral("v1.10.0");
    auto changedAsset = asset(tag, QStringLiteral("plugin.pluginpkg"));
    changedAsset.insert("digest", QStringLiteral("sha256:") + newHash);
    server.publishedReleases = {release(tag, {changedAsset})};
    etag = R"(W/"release-2")";
    releaseStatus = 200;
    const auto replacement = releases.resolve(query);
    check(replacement.hasValue() && replacement.value() && replacement.value()->sha256 == newHash,
          "a changed successful response replaces the old asset checksum");

    now += 31000;
    expectedValidator = etag;
    etag = R"("unrelated")";
    releaseStatus = 304;
    check(!releases.resolve(query).hasValue(), "mismatched 304 must never resurrect cached metadata");
    expectedValidator.clear();
    check(!releases.resolve(query).hasValue(), "unsolicited 304 must fail without a verified cached payload");
}

void repositoryStars()
{
    FakeGitHub server;
    qint64 now = 1000;
    const Releases releases(server.transport(), [&] { return now; });
    const auto count = releases.repositoryStars(repository, 42);
    check(count.hasValue() && count.value() == 137 && server.urls.size() == 1,
          "repository stars only need public repository metadata");
    check(!releases.repositoryStars(repository + QStringLiteral("/releases"), 42).hasValue() &&
          !releases.repositoryStars(QStringLiteral("https://unknown.test/Example/Plugin"), 42).hasValue() &&
          !releases.repositoryStars(repository, 43).hasValue() && server.urls.size() == 1,
          "repository statistics reject non-root URLs and do not bypass the pinned ID through the cache");
    const auto release = releases.resolve({repository + QStringLiteral("/releases/latest"), {}, 42});
    check(release.hasValue() && release.value() && server.urls.size() == 2,
          "update checks share the repository cache with statistics");

    now += 31000;
    server.stargazers = 0;
    const auto empty = releases.repositoryStars(repository, 0);
    check(empty.hasValue() && empty.value() == 0, "zero stars is valid for a public repository");

    now += 31000;
    server.stargazers = 1.5;
    check(!releases.repositoryStars(repository, 42).hasValue() &&
          releases.resolve({repository + QStringLiteral("/releases/latest"), {}, 42}).hasValue(),
          "an unavailable star count must not break release lookup");

    now += 31000;
    server.repositoryStatus = 429;
    check(!releases.repositoryStars(repository, 42).hasValue(), "statistics respect API rate limits");
    const auto requests = server.urls.size();
    check(!releases.resolve({repository + QStringLiteral("/releases/latest"), {}, 42}).hasValue() && server.urls.size() == requests,
          "a statistics request that reached the rate limit shares the cooldown with release checks");
}

void rateLimits()
{
    FakeGitHub server;
    const auto fixture = server.transport();
    qint64 now = 1700000000000;
    const ReleaseQuery query{repository + QStringLiteral("/releases/latest"), {}, 42};
    int requests = 0;
    HttpResponse limit;
    const Releases releases([&](const auto& url, const auto& accept, auto maxBytes, const auto& cancel,
                                 const auto& receive, const QByteArray& etag) -> Result<HttpResponse> {
        ++requests;
        if (url.host() == QStringLiteral("api.github.com") && limit.status != 0)
            return Result<HttpResponse>::success(limit);
        return fixture(url, accept, maxBytes, cancel, receive, etag);
    }, [&] { return now; });

    limit.status = 429;
    limit.retryAfterSeconds = 17;
    check(!releases.resolve(query).hasValue() && requests == 1, "publish explicit rate limit without retry");
    now += 16000;
    check(!releases.resolve(query).hasValue() && requests == 1, "suppress same-host requests during Retry-After");

    QTemporaryDir destination;
    const auto version = QStringLiteral("1.10.0");
    const auto name = QStringLiteral("plugin.pluginpkg");
    const auto url = QUrl(repository + QStringLiteral("/releases/download/v") + version + QLatin1Char('/') + name);
    const ReleaseAsset approved{repository, version, name, sha256, 42, contents.size(), url};
    check(releases.download(approved, destination.filePath(name), 1024).hasValue() && requests == 3,
          "API host throttling must not block verified asset downloads on different hosts");
    check(releases.download(approved, destination.filePath(QStringLiteral("other.pluginpkg")), 1024).hasValue() &&
          requests == 5, "asset downloads must never use a response-body cache");

    now += 1000;
    limit.status = 403;
    limit.retryAfterSeconds = 0;
    limit.rateLimitExhausted = true;
    limit.rateLimitReset = now / 1000 + 90;
    check(!releases.resolve(query).hasValue() && requests == 6, "use the explicit GitHub rate reset timestamp");
    now += 89000;
    check(!releases.resolve(query).hasValue() && requests == 6, "block same-host requests before the primary rate reset");
    now += 1000;
    limit.status = 0;
    check(releases.resolve(query).hasValue() && requests == 8, "resume lookup at the reset time");
}

void authenticatedRateLimits()
{
    FakeGitHub server;
    const auto fixture = server.transport();
    qint64 now = 1700000000000;
    int apiRequests = 0;
    int assetRequests = 0;
    int unauthorized = 0;
    HttpResponse anonymousLimit;
    anonymousLimit.status = 403;
    anonymousLimit.rateLimitExhausted = true;
    anonymousLimit.rateLimitReset = now / 1000 + 90;
    HttpResponse accountResponse;
    const Releases anonymous([&](const auto& url, const auto& accept, auto maxBytes, const auto& stop,
                                 const auto& receive, const auto& etag, const QByteArray& bearer) -> Result<HttpResponse> {
        if (url.host() != QStringLiteral("api.github.com")) {
            check(bearer.isEmpty(), "download hosts must never receive the OAuth token");
            ++assetRequests;
        } else {
            ++apiRequests;
            if (bearer.isEmpty() && anonymousLimit.status) return Result<HttpResponse>::success(anonymousLimit);
            if (!bearer.isEmpty()) {
                check(bearer == "token-a" || bearer == "token-b", "REST request should retain its own bearer");
                if (accountResponse.status) return Result<HttpResponse>::success(accountResponse);
            }
        }
        return fixture(url, accept, maxBytes, stop, receive, etag);
    }, [&] { return now; });

    const auto connect = [&] { return anonymous.withCredentials("token-a", 12, [&] { ++unauthorized; }); };
    const ReleaseQuery query{repository + QStringLiteral("/releases/latest"), {}, 42};
    check(!anonymous.resolve(query).hasValue() && apiRequests == 1, "anonymous process consumes the IP quota");
    const auto account = connect();
    const auto resolved = account->resolve(query);
    check(resolved.hasValue() && resolved.value() && apiRequests == 3,
          "an anonymous primary limit must not prevent account release discovery");
    check(!anonymous.resolve(query).hasValue() && apiRequests == 3, "connecting preserves the anonymous cooldown");

    QTemporaryDir destination;
    check(account->download(*resolved.value(), destination.filePath("installer.pluginpkg"), 1024).hasValue() && assetRequests == 2,
          "authenticated lookup downloads verified assets with anonymous requests");

    accountResponse = anonymousLimit;
    accountResponse.rateLimitReset = now / 1000 + 120;
    check(!connect()->resolve(query).hasValue() && apiRequests == 4, "a new authorization performs its own metadata lookup");
    check(!connect()->resolve(query).hasValue() && apiRequests == 4, "reauthorizing the same account preserves its primary quota");
    accountResponse.status = 0;
    check(anonymous.withCredentials("token-b", 34)->resolve(query).hasValue() && apiRequests == 6,
          "account primary quotas are independent");

    now += 120000;
    accountResponse = {};
    accountResponse.status = 429;
    accountResponse.retryAfterSeconds = 17;
    check(!connect()->resolve(query).hasValue() && apiRequests == 7, "an account request is subject to secondary limits");
    const auto signedOut = account->withCredentials({}, 0);
    check(!signedOut->resolve(query).hasValue() && apiRequests == 7, "sign-out respects shared Retry-After");
    check(!anonymous.withCredentials("token-b", 34)->resolve(query).hasValue() && apiRequests == 7,
          "a different account also respects shared Retry-After");

    now += 17000;
    accountResponse = {};
    accountResponse.status = 401;
    check(!connect()->resolve(query).hasValue() && apiRequests == 8 && unauthorized == 1,
          "an authenticated 401 reports a rejected token without retrying");
    anonymousLimit = accountResponse;
    check(!signedOut->resolve(query).hasValue() && apiRequests == 9 && unauthorized == 1,
          "anonymous 401 does not invalidate an authenticated session");

    accountResponse.status = 302;
    accountResponse.redirect = QUrl(QStringLiteral("https://api.github.com.evil.invalid/release"));
    check(!connect()->resolve(query).hasValue() && apiRequests == 10 && assetRequests == 2,
          "authenticated redirects to an unapproved origin are rejected before transport");
}

void concurrentMetadata()
{
    using namespace std::chrono_literals;
    std::promise<void> started;
    std::promise<void> resume;
    const auto permitted = resume.get_future().share();
    std::atomic<int> requests{0};
    std::atomic<int> waiterChecks{0};
    const Releases releases([&](const auto&, const auto&, auto, const auto&, const auto&, const auto&) {
        if (requests.fetch_add(1) == 0) started.set_value();
        permitted.wait();
        HttpResponse response;
        response.status = 404;
        return Result<HttpResponse>::success(std::move(response));
    });
    const ReleaseQuery query{repository, {}, 42};
    auto first = std::async(std::launch::async, [&] { return releases.resolve(query); });
    started.get_future().wait();
    auto second = std::async(std::launch::async, [&] {
        return releases.resolve(query, [&] { ++waiterChecks; return false; });
    });
    const auto until = std::chrono::steady_clock::now() + 1s;
    while (waiterChecks.load() < 2 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(1ms);
    resume.set_value();
    check(!first.get().hasValue() && !second.get().hasValue() && requests.load() == 1,
          "concurrent callers must coalesce a REST request even when its response is not cacheable");
}
#ifdef Q_OS_WIN
void recoverStalledDownload(ReleaseAsset asset)
{
    using namespace std::chrono_literals;
    LoopbackHttpServer stalled;
    LoopbackHttpServer healthy;
    std::atomic<int> attempts{0};
    std::promise<void> retried;
    const Releases releases([&](const QUrl& url, const QByteArray& accept, qint64 limit, const Cancelled& stop,
                                const Receive& receive, const QByteArray& etag, const QByteArray& bearer) {
        const int attempt = ++attempts;
        if (attempt == 2) retried.set_value();
        auto& server = attempt == 1 ? stalled : healthy;
        auto response = getReleaseResponse(server.url(url.path()), accept, limit, stop, receive, etag, bearer);
        if (attempt == 1)
            check(!response.hasValue() && response.error().phase == requestTimeoutPhase &&
                  response.error().message.find("12002") != std::string::npos, "identify native WinHTTP timeout");
        return response;
    }, {});
    QTemporaryDir stage;
    check(stage.isValid(), "create timeout test directory");
    const auto path = stage.filePath(asset.name);
    const QByteArray prefix(64 * 1024, 'a');
    const auto payload = prefix + 'b';
    asset.size = payload.size();
    asset.sha256 = QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex());
    std::promise<void> nearComplete;
    auto download = std::async(std::launch::async, [&] {
        return releases.download(asset, path, asset.size, {}, [&](qint64 bytes, qint64 total) {
            if (attempts == 1 && bytes == total - 1) nearComplete.set_value();
        });
    });
    check(stalled.receiveRequest().startsWith("GET "), "receive the first asset request");
    const auto headers = "HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(asset.size) + "\r\n\r\n";
    stalled.send(headers + prefix);
    check(nearComplete.get_future().wait_for(5s) == std::future_status::ready, "stage all but the last byte");
    auto retry = retried.get_future();
    check(retry.wait_for(11s) == std::future_status::timeout, "allow a stall beyond the previous ten-second limit");
    check(retry.wait_for(45s) == std::future_status::ready, "retry a timed-out WinHTTP read");
    check(!QFile::exists(path) && healthy.receiveRequest().startsWith("GET "), "keep partial download private");
    // 第二次传完声明的字节后保持连接，验证无需额外等待 EOF。
    healthy.send("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + payload);
    check(download.wait_for(5s) == std::future_status::ready, "stop reading at the verified release size");
    QFile saved(path);
    check(download.get().hasValue() && attempts == 2 && saved.open(QIODevice::ReadOnly) && saved.readAll() == payload,
          "verify and commit the replacement bytes after a real WinHTTP timeout");
}

void cancelStalledDownload(ReleaseAsset asset)
{
    using namespace std::chrono_literals;
    LoopbackHttpServer server;
    const Releases releases([&](const QUrl& url, const QByteArray& accept, qint64 limit, const Cancelled& stop,
                                const Receive& receive, const QByteArray& etag, const QByteArray& bearer) {
        return getReleaseResponse(server.url(url.path()), accept, limit, stop, receive, etag, bearer);
    }, {});
    const QByteArray chunk(64 * 1024, 'a');
    asset.size = chunk.size() + 1;
    asset.sha256 = QString::fromLatin1(QCryptographicHash::hash(chunk + 'b', QCryptographicHash::Sha256).toHex());
    QTemporaryDir staging;
    check(staging.isValid(), "create the download staging directory");
    const auto path = staging.filePath(asset.name);
    std::promise<void> partial;
    std::atomic<bool> stop{false};
    auto download = std::async(std::launch::async, [&] {
        return releases.download(asset, path, asset.size, [&] { return stop.load(); }, [&](qint64 bytes, qint64) {
            if (bytes == chunk.size()) partial.set_value();
        });
    });
    const auto request = server.receiveRequest();
    check(request.startsWith("GET " + asset.url.path().toUtf8() + " "), "receive the asset request");
    server.send("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(asset.size) + "\r\n\r\n" + chunk);
    check(partial.get_future().wait_for(2s) == std::future_status::ready, "stage the first part of the asset");
    check(download.wait_for(100ms) == std::future_status::timeout, "download waits for the missing final byte");
    stop.store(true);
    check(download.wait_for(2s) == std::future_status::ready, "cancel a pending read while the server is still open");
    const auto result = download.get();
    check(!result.hasValue() && result.error().code == ErrorCode::OperationCancelled && !QFile::exists(path),
          "a stalled download is cancelled without publishing a partial file");
}
#endif
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    FakeGitHub server;
    qint64 now = 0;
    Releases releases(server.transport(), [&] { return now; });

    const auto options = releases.candidates({repository, QStringLiteral("1.2.0"), 42});
    check(options.hasValue() && options.value().size() == 2, "only newer compatible, digest-bearing assets should match");
    check(options.value().front().version == QStringLiteral("1.10.0"), "sort and compare full numeric versions");
    check(options.value().front().repository == repository && options.value().front().repositoryId == 42,
          "candidate should carry the verified repository");
    const auto allOptions = releases.candidates({repository, {}, 42});
    check(allOptions.hasValue() && allOptions.value().size() == 3 &&
          allOptions.value().front().version == QStringLiteral("1.10.0") &&
          allOptions.value().back().version == QStringLiteral("1.2.0"), "version sorting must span release pages");
    const auto cloneUrl = releases.resolve({repository + QStringLiteral(".git"), {}, 42});
    check(cloneUrl.hasValue() && cloneUrl.value() && cloneUrl.value()->repository == repository,
          "public HTTPS clone links should resolve to the canonical repository");

    const auto exact = releases.candidates({repository + QStringLiteral("/releases/download/v1.10.0/plugin-windows-x64.pluginpkg"), {}, 42});
    check(exact.hasValue() && exact.value().size() == 1 &&
          exact.value().front().name == QStringLiteral("plugin-windows-x64.pluginpkg"), "exact links must restrict selection");
    auto requestCount = server.urls.size();
    check(!releases.candidates({QStringLiteral("https://github.com.evil.invalid/Example/Plugin"), {}}).hasValue() &&
          !releases.candidates({QStringLiteral("https://token@github.com/Example/Plugin"), {}}).hasValue() &&
          !releases.candidates({QStringLiteral("http://github.com/Example/Plugin"), {}}).hasValue() &&
          !releases.candidates({QStringLiteral("https://github.com/Example/Plugin/releases/tag/foo%2fbar"), {}}).hasValue() &&
          server.urls.size() == requestCount, "malformed and off-site repository links must be rejected before networking");

    check(!releases.candidates({repository, {}, 99}).hasValue(), "repository identity changes must fail");
    now += 31000;
    server.reportedRepository = QStringLiteral("Other/Plugin");
    check(!releases.candidates({repository, {}, 42}).hasValue(), "owner transfers require approval");
    now += 31000;
    server.reportedRepository = QStringLiteral("Example/Renamed");
    check(!releases.candidates({repository, {}, 42}).hasValue(), "repository renames require source review");
    now += 31000;
    server.reportedRepository = QStringLiteral("Example/Plugin");
    server.privateRepository = true;
    check(!releases.candidates({repository, {}, 42}).hasValue(), "private sources must be rejected");
    server.privateRepository = false;

    QTemporaryDir directory;
    check(directory.isValid(), "test needs a temporary directory");
    const auto file = directory.filePath(QStringLiteral("plugin.pluginpkg"));
    const auto downloadedAsset = options.value().front();
#ifdef Q_OS_WIN
    recoverStalledDownload(downloadedAsset);
    cancelStalledDownload(downloadedAsset);
#endif
    std::vector<qint64> progress;
    const auto download = releases.download(downloadedAsset, file, 1024, {}, [&](qint64 received, qint64 total) {
        check(total == contents.size(), "verified asset metadata should give the total");
        progress.push_back(received);
    });
    QFile saved(file);
    check(download.hasValue() && saved.open(QIODevice::ReadOnly) && saved.readAll() == contents,
          "valid CDN download must commit original bytes");
    check(progress.size() == 3 && progress.front() == 0 && progress.back() == contents.size(),
          "download must publish initial and chunked progress");

    const auto uncommitted = directory.filePath(QStringLiteral("uncommitted.pluginpkg"));
    auto wrong = downloadedAsset;
    wrong.sha256 = QString(64, QLatin1Char('0'));
    check(!releases.download(wrong, uncommitted, 1024).hasValue() && !QFile::exists(uncommitted),
          "digest mismatch must leave no committed file");
    requestCount = server.urls.size();
    check(!releases.download(downloadedAsset, uncommitted, 3).hasValue() && !QFile::exists(uncommitted) &&
          server.urls.size() == requestCount, "known oversized asset must fail before networking");
    server.payload += "too much";
    check(!releases.download(downloadedAsset, uncommitted, 1024).hasValue() && !QFile::exists(uncommitted),
          "streamed bytes cannot exceed the asset size");
    server.payload = contents.left(contents.size() - 1);
    check(!releases.download(downloadedAsset, uncommitted, 1024).hasValue() && !QFile::exists(uncommitted),
          "end of stream before the release size must not commit a partial asset");
    server.payload = contents;

    bool stop = false;
    const auto cancelled = releases.download(downloadedAsset, uncommitted, 1024, [&] { return stop; },
        [&](qint64 received, qint64) { if (received > 0) stop = true; });
    check(!cancelled.hasValue() && cancelled.error().code == ErrorCode::OperationCancelled && !QFile::exists(uncommitted),
          "cancellation during download must leave no committed file");

    server.assetRedirect = QUrl(QStringLiteral("https://release-assets.githubusercontent.com.evil.invalid/file"));
    requestCount = server.urls.size();
    check(!releases.download(downloadedAsset, uncommitted, 1024).hasValue() && !QFile::exists(uncommitted) &&
          server.urls.size() == requestCount + 1, "redirects must remain on the official binary CDN");
    compatibility();
    platformUpdates();
    metadataCache();
    repositoryStars();
    rateLimits();
    authenticatedRateLimits();
    concurrentMetadata();
}
