#include "github_releases.hpp"
#include "desktop_text.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringList>
#include <QUrlQuery>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>

#ifdef Q_OS_WIN
#include "winhttp_exchange.hpp"
#endif

namespace plugin_runtime::github {
namespace {
constexpr qint64 maxMetadata = 4 * 1024 * 1024;
constexpr qint64 maxCachedMetadata = 16 * 1024 * 1024;
constexpr std::size_t maxCacheEntries = 64;
constexpr qint64 freshForMs = 30 * 1000;
constexpr qint64 maxDescriptor = 16 * 1024;
constexpr int maxRedirects = 5;
constexpr int maxReleasePages = 3;
constexpr int transferBudgetMs = 10 * 60 * 1000;
constexpr int maxDownloadAttempts = 3;
const QByteArray jsonMedia = "application/vnd.github+json";
const QByteArray binaryMedia = "application/octet-stream";
const QString platformManifestMedia = QStringLiteral("application/vnd.plugin-runtime.platform-release+json");
const QString apiHost = QStringLiteral("api.github.com");
const QString repositoryApi = QStringLiteral("https://api.github.com/repos/");

ErrorInfo failure(const char* message, ErrorCode code = ErrorCode::ConfigInvalid)
{
    auto error = makeError(code, workspaceText(message).toStdString());
    error.phase = "github-releases";
    return error;
}

ErrorInfo cancelled()
{
    return failure("github.cancelled", ErrorCode::OperationCancelled);
}

bool isCancelled(const Cancelled& stop) { return stop && stop(); }

bool secureUrl(const QUrl& url)
{
    return url.isValid() && url.scheme() == QStringLiteral("https") && url.port(443) == 443 &&
           !url.authority(QUrl::FullyEncoded).contains(QLatin1Char('@')) && !url.hasFragment() &&
           url.toEncoded().size() <= 8192;
}

bool assetHost(const QUrl& url)
{
    const auto host = url.host();
    return host == QStringLiteral("release-assets.githubusercontent.com") ||
           host == QStringLiteral("objects.githubusercontent.com") ||
           host == QStringLiteral("github-releases.githubusercontent.com") ||
           host == QStringLiteral("github-production-release-asset-2e65be.s3.amazonaws.com");
}

struct Link {
    QString owner, repository, tag, asset;
    bool latest = false;
    QString fullName() const { return owner + QLatin1Char('/') + repository; }
};

bool validOwner(const QString& owner)
{
    static const QRegularExpression pattern(QStringLiteral("\\A[A-Za-z0-9](?:[A-Za-z0-9-]{0,37}[A-Za-z0-9])?\\z"));
    return pattern.match(owner).hasMatch();
}

bool validRepository(const QString& repository)
{
    static const QRegularExpression pattern(QStringLiteral("\\A[A-Za-z0-9_.-]{1,100}\\z"));
    return pattern.match(repository).hasMatch() && repository != QStringLiteral(".") &&
           repository != QStringLiteral("..") && !repository.endsWith(QStringLiteral(".git"), Qt::CaseInsensitive);
}

bool validPathField(const QString& value)
{
    static const QRegularExpression pattern(QStringLiteral("\\A[A-Za-z0-9_+.-]{1,255}\\z"));
    return pattern.match(value).hasMatch() && value != QStringLiteral(".") && value != QStringLiteral("..");
}

bool validAssetField(const QString& value)
{
    return !value.isEmpty() && value != QStringLiteral(".") && value != QStringLiteral("..") &&
           std::none_of(value.cbegin(), value.cend(), [](QChar c) {
               return c == QLatin1Char('/') || c == QLatin1Char('\\') || c.category() == QChar::Other_Control;
           });
}

std::optional<Link> parseLink(const QUrl& url, bool allowRelease = true)
{
    if (!secureUrl(url) || url.host() != QStringLiteral("github.com") || url.hasQuery()) return {};
    auto path = url.path(QUrl::FullyEncoded);
    if (!path.startsWith(QLatin1Char('/'))) return {};
    path.remove(0, 1);
    if (path.endsWith(QLatin1Char('/'))) path.chop(1);
    auto parts = path.split(QLatin1Char('/'));
    for (auto& part : parts) part = QUrl::fromPercentEncoding(part.toLatin1());
    if (parts.size() == 2 && parts[1].endsWith(QStringLiteral(".git"), Qt::CaseInsensitive)) parts[1].chop(4);
    if (parts.size() < 2 || !validOwner(parts[0]) || !validRepository(parts[1])) return {};
    Link link{parts[0], parts[1], {}, {}, false};
    if (parts.size() == 2) return link;
    if (!allowRelease || parts[2] != QStringLiteral("releases")) return {};
    if (parts.size() == 3) return link;
    if (parts.size() == 4 && parts[3] == QStringLiteral("latest")) {
        link.latest = true;
        return link;
    }
    if (parts.size() < 5 || !validPathField(parts[4])) return {};
    link.tag = parts[4];
    if (parts.size() == 5 && parts[3] == QStringLiteral("tag")) return link;
    if (parts.size() != 6 || parts[3] != QStringLiteral("download") || !validAssetField(parts[5])) return {};
    link.asset = parts[5];
    return link;
}

QString stableVersion(QString version)
{
    static const QRegularExpression pattern(QStringLiteral("\\A(?:0|[1-9][0-9]*)(?:\\.(?:0|[1-9][0-9]*)){2}\\z"));
    if (version.startsWith(QLatin1Char('v'))) version.remove(0, 1);
    return version.size() <= 64 && pattern.match(version).hasMatch() ? version : QString{};
}

bool newer(const QString& lhs, const QString& rhs)
{
    const auto left = lhs.split(QLatin1Char('.'));
    const auto right = rhs.split(QLatin1Char('.'));
    for (int index = 0; index < left.size(); ++index) {
        if (left[index].size() != right[index].size()) return left[index].size() > right[index].size();
        if (left[index] != right[index]) return left[index] > right[index];
    }
    return false;
}

QString digest(const QString& value)
{
    static const QRegularExpression pattern(QStringLiteral("\\A[0-9a-fA-F]{64}\\z"));
    return pattern.match(value).hasMatch() ? value.toLower() : QString{};
}

qint64 positiveNumber(const QJsonValue& value)
{
    constexpr double maxExact = 9007199254740991.0;
    const auto number = value.toDouble();
    if (number < 1.0 || number > maxExact) return 0;
    const auto integer = static_cast<qint64>(number);
    return static_cast<double>(integer) == number ? integer : 0;
}

bool validPackageName(const QString& name)
{
    if (!validPathField(name) || !name.endsWith(QStringLiteral(".pluginpkg"), Qt::CaseInsensitive)) return false;

    static const QRegularExpression platform(QStringLiteral(
        "(?:\\A|[-_.])(windows|linux|macos|darwin|osx)[-_.](x64|x86_64|amd64|x86|aarch64|arm64)\\.pluginpkg\\z"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = platform.match(name.toLower());
    if (!match.hasMatch()) return true;
    const auto architecture = match.captured(2);
    return match.captured(1) == QStringLiteral("windows") &&
           (architecture == QStringLiteral("x64") || architecture == QStringLiteral("x86_64") ||
            architecture == QStringLiteral("amd64"));
}

bool sameAsset(const QUrl& url, const QString& repository, const QString& tag, const QString& name)
{
    const auto link = parseLink(url);
    return link && link->fullName().compare(repository, Qt::CaseInsensitive) == 0 &&
           link->tag == tag && link->asset == name;
}

using HttpResult = Result<HttpResponse>;

#ifdef Q_OS_WIN
QString responseHeader(HINTERNET request, DWORD field, LPCWSTR name = WINHTTP_HEADER_NAME_BY_INDEX)
{
    DWORD size = 0;
    if (WinHttpQueryHeaders(request, field, name, WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER || size > 64 * 1024)
        return {};
    std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 1);
    if (!WinHttpQueryHeaders(request, field, name, buffer.data(), &size, WINHTTP_NO_HEADER_INDEX)) return {};
    return QString::fromWCharArray(buffer.data());
}

HttpResult winError(DWORD nativeCode)
{
    if (nativeCode == ERROR_CANCELLED) return HttpResult::failure(cancelled());
    const bool timeout = nativeCode == ERROR_WINHTTP_TIMEOUT;
    auto error = failure(timeout ? "github.requestTimedOut" : "github.connectionFailed", ErrorCode::ConfigIo);
    if (timeout) error.phase = requestTimeoutPhase;
    error.message += " (" + std::to_string(nativeCode) + ")";
    return HttpResult::failure(std::move(error));
}
#endif
} // namespace

#ifdef Q_OS_WIN
HttpResult getReleaseResponse(const QUrl& url, const QByteArray& accept, qint64 limit,
                              const Cancelled& stop, const Receive& receive, const QByteArray& ifNoneMatch,
                              const QByteArray& bearer)
{
    WinHttpExchange exchange(stop);
    constexpr WinHttpExchange::Timeouts metadata{5000, 10000};
    constexpr WinHttpExchange::Timeouts asset{15000, 30000};
    const auto timeouts = accept == binaryMedia ? asset : metadata;
    if (const auto error = exchange.open(url, L"PluginRuntime Releases/1", L"GET", timeouts)) return winError(error);
    auto headers = QStringLiteral("Accept: %1\r\n").arg(QString::fromLatin1(accept));
    if (accept == jsonMedia) headers += QStringLiteral("X-GitHub-Api-Version: 2022-11-28\r\n");
    if (!ifNoneMatch.isEmpty()) headers += QStringLiteral("If-None-Match: %1\r\n").arg(QString::fromLatin1(ifNoneMatch));
    if (!bearer.isEmpty()) headers += QStringLiteral("Authorization: Bearer %1\r\n").arg(QString::fromLatin1(bearer));
    if (const auto error = exchange.send(headers.toStdWString(), {})) return winError(error);

    const auto request = exchange.handle();
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX)) return winError(GetLastError());
    HttpResponse response;
    response.status = static_cast<int>(status);
    if (status >= 300 && status < 400) {
        response.redirect = QUrl(responseHeader(request, WINHTTP_QUERY_LOCATION), QUrl::StrictMode);
    }
    if (status == 403 || status == 429)
        response.retryAfterSeconds = responseHeader(request, WINHTTP_QUERY_CUSTOM, L"Retry-After").toInt();
    if (accept == jsonMedia)
        response.etag = responseHeader(request, WINHTTP_QUERY_CUSTOM, L"ETag").toLatin1();
    response.rateLimitExhausted = responseHeader(request, WINHTTP_QUERY_CUSTOM, L"X-RateLimit-Remaining") == QStringLiteral("0");
    if (response.rateLimitExhausted)
        response.rateLimitReset = responseHeader(request, WINHTTP_QUERY_CUSTOM, L"X-RateLimit-Reset").toLongLong();
    if (status != 200) return HttpResult::success(std::move(response));

    bool hasLength = false;
    const auto length = responseHeader(request, WINHTTP_QUERY_CONTENT_LENGTH).toLongLong(&hasLength);
    if (hasLength && (length < 0 || length > limit))
        return HttpResult::failure(failure("github.responseTooLarge"));
    if (accept == jsonMedia)
        response.links = responseHeader(request, WINHTTP_QUERY_CUSTOM, L"Link").toLatin1();

    QDeadlineTimer deadline(transferBudgetMs);
    qint64 received = 0;
    for (;;) {
        if (deadline.hasExpired()) return HttpResult::failure(failure("github.connectionFailed", ErrorCode::ConfigIo));
        DWORD bytes = 0;
        // 发行资产的长度已确定，尾块只读剩余字节，避免等连接关闭。元数据多读一字节判断越界。
        const auto maximum = limit - received + (accept == binaryMedia ? 0 : 1);
        if (const auto error = exchange.read(bytes, maximum)) return winError(error);
        if (bytes == 0) break;
        received += bytes;
        if (received > limit) return HttpResult::failure(failure("github.responseTooLarge"));
        const auto written = receive(QByteArray::fromRawData(exchange.data(), static_cast<int>(bytes)));
        if (!written.hasValue()) return HttpResult::failure(written.error());
        // The release fixes the binary size. The caller verifies its digest before committing.
        if (accept == binaryMedia && received == limit) break;
    }
    return HttpResult::success(std::move(response));
}
#else
HttpResult getReleaseResponse(const QUrl&, const QByteArray&, qint64, const Cancelled&, const Receive&,
                              const QByteArray&, const QByteArray&)
{
    return HttpResult::failure(failure("github.platformUnavailable"));
}
#endif

namespace {
HttpResult request(const HttpGet& get, QUrl url, const QByteArray& accept, qint64 limit,
                   const Cancelled& stop, const Receive& receive, const QUrl& cachedUrl = {},
                   const QByteArray& etag = {})
{
    const bool api = accept == jsonMedia;
    for (int redirects = 0; redirects <= maxRedirects; ++redirects) {
        const bool allowed = api ? url.host() == apiHost :
            (redirects == 0 ? url.host() == QStringLiteral("github.com") : assetHost(url));
        if (!allowed || !secureUrl(url)) return HttpResult::failure(failure("github.invalidRedirect"));
        if (isCancelled(stop)) return HttpResult::failure(cancelled());
        auto response = get(url, accept, limit, stop, receive, url == cachedUrl ? etag : QByteArray{});
        if (!response.hasValue()) return response;
        if (isCancelled(stop)) return HttpResult::failure(cancelled());
        const auto status = response.value().status;
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
            response.value().responseUrl = url;
            return response;
        }
        if (response.value().redirect.isEmpty()) break;
        url = url.resolved(response.value().redirect);
    }
    return HttpResult::failure(failure("github.invalidRedirect"));
}

ErrorInfo responseError(const HttpResponse& response)
{
    if (response.status == 403 || response.status == 429) {
        auto error = failure("github.accessRestricted", ErrorCode::ConfigIo);
        if (response.retryAfterSeconds > 0)
            error.message += " " + workspaceText("github.retryAfter").arg(response.retryAfterSeconds).toStdString();
        return error;
    }
    auto error = failure("github.responseFailed", ErrorCode::ConfigIo);
    error.message += " (" + std::to_string(response.status) + ")";
    return error;
}

struct JsonResponse {
    QJsonDocument document;
    bool next = false;
    int status = 200;
    QByteArray etag;
    QUrl responseUrl;
    qint64 bytes = 0;
};

struct RepositoryMetadata {
    QString fullName;
    qint64 id;
    std::optional<qint64> stars;
};

QByteArray validEtag(const QByteArray& tag)
{
    if (tag.size() > 512) return {};
    const int first = tag.startsWith("W/") ? 2 : 0;
    if (tag.size() - first < 2 || tag[first] != '"' || tag.back() != '"') return {};
    for (int index = first + 1; index < tag.size() - 1; ++index) {
        const auto c = static_cast<unsigned char>(tag[index]);
        if (c < 0x21 || c > 0x7e || c == '"') return {};
    }
    return tag;
}

Result<JsonResponse> fetchMetadata(const HttpGet& get, const QUrl& url, const Cancelled& stop,
                                   const std::optional<JsonResponse>& prior)
{
    using Output = Result<JsonResponse>;
    QByteArray payload;
    const auto cachedUrl = prior ? prior->responseUrl : QUrl{};
    const auto etag = prior ? prior->etag : QByteArray{};
    auto reply = request(get, url, jsonMedia, maxMetadata, stop, [&](const QByteArray& bytes) {
        if (bytes.size() > maxMetadata - payload.size()) return Result<void>::failure(failure("github.responseTooLarge"));
        payload.append(bytes);
        return Result<void>::success();
    }, cachedUrl, etag);
    if (!reply.hasValue()) return Output::failure(reply.error());
    const auto& response = reply.value();
    if (response.status == 404) return Output::success({{}, false, 404, {}, {}, 0});
    if (response.status == 304) {
        if (etag.isEmpty() || response.responseUrl != cachedUrl || !payload.isEmpty() ||
            (!response.etag.isEmpty() && response.etag != etag))
            return Output::failure(failure("github.invalidMetadata"));
        return Output::success(*prior);
    }
    if (response.status != 200) return Output::failure(responseError(response));
    auto json = QJsonDocument::fromJson(payload);
    if (json.isNull()) return Output::failure(failure("github.invalidMetadata"));
    return Output::success({std::move(json), response.links.contains("rel=\"next\""), 200,
                            validEtag(response.etag), response.responseUrl, payload.size()});
}

Result<void> receiveAsset(const HttpGet& get, const ReleaseAsset& asset, qint64 maxBytes,
                          const Cancelled& stop, const Receive& receive, const Progress& progress = {})
{
    if (asset.size > maxBytes) return Result<void>::failure(failure("github.responseTooLarge"));
    if (isCancelled(stop)) return Result<void>::failure(cancelled());
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 received = 0;
    if (progress) progress(0, asset.size);
    const auto response = request(get, asset.url, binaryMedia, asset.size, stop, [&](const QByteArray& bytes) {
        if (isCancelled(stop)) return Result<void>::failure(cancelled());
        if (bytes.size() > asset.size - received) return Result<void>::failure(failure("github.responseTooLarge"));
        const auto stored = receive(bytes);
        if (!stored.hasValue()) return stored;
        hash.addData(bytes);
        received += bytes.size();
        if (progress) progress(received, asset.size);
        return Result<void>::success();
    });
    if (!response.hasValue()) return Result<void>::failure(response.error());
    if (response.value().status != 200) return Result<void>::failure(responseError(response.value()));
    if (isCancelled(stop)) return Result<void>::failure(cancelled());
    if (received != asset.size || hash.result().toHex() != asset.sha256.toLatin1().toLower())
        return Result<void>::failure(failure("github.assetVerificationFailed"));
    return Result<void>::success();
}

struct Release {
    QJsonArray assets;
    QString tag, version, markdown;
};

std::optional<Release> readRelease(const QJsonObject& json, const Link& link,
                                   const ReleaseQuery& query, const QString& installed)
{
    if (json.value("draft") != QJsonValue(false) || json.value("prerelease") != QJsonValue(false)) return {};
    if ((query.requireImmutable || query.kind == ReleaseKind::Platform) &&
        json.value("immutable") != QJsonValue(true)) return {};
    const auto tag = json.value("tag_name").toString();
    const auto version = stableVersion(tag);
    if (version.isEmpty() || (!link.tag.isEmpty() && link.tag != tag) ||
        (!installed.isEmpty() && !newer(version, installed))) return {};
    QString markdown;
    if (query.kind == ReleaseKind::Platform) {
        if (tag != QLatin1Char('v') + version) return {};
        const auto body = json.value("body").toString();
        if (body.size() <= 256 * 1024) markdown = body.trimmed();
    }
    return Release{json.value("assets").toArray(), tag, version, std::move(markdown)};
}

std::optional<ReleaseAsset> readAsset(const QJsonObject& asset, const Release& release,
                                      const QString& repository, qint64 repositoryId)
{
    const auto name = asset.value("name").toString();
    const auto size = positiveNumber(asset.value("size"));
    const auto hash = asset.value("digest").toString();
    const QUrl url(asset.value("browser_download_url").toString(), QUrl::StrictMode);
    if (asset.value("state").toString() != QStringLiteral("uploaded") || size == 0 ||
        !hash.startsWith(QStringLiteral("sha256:")) || !sameAsset(url, repository, release.tag, name)) return {};
    const auto sha256 = digest(hash.mid(7));
    if (sha256.isEmpty()) return {};
    return ReleaseAsset{QStringLiteral("https://github.com/") + repository, release.version, name, sha256,
                        repositoryId, size, url, {}, {}, {}, {}, release.markdown};
}

using Assets = Result<std::vector<ReleaseAsset>>;

Result<QJsonObject> readDescriptor(const HttpGet& get, const QJsonObject& metadata, const Release& release,
                                   const QString& repository, qint64 repositoryId, const Cancelled& stop)
{
    using Output = Result<QJsonObject>;
    const auto asset = readAsset(metadata, release, repository, repositoryId);
    if (!asset || asset->size > maxDescriptor) return Output::success({});
    QByteArray payload;
    const auto received = receiveAsset(get, *asset, maxDescriptor, stop, [&](const QByteArray& bytes) {
        payload.append(bytes);
        return Result<void>::success();
    });
    if (!received.hasValue()) {
        if (received.error().code == ErrorCode::ConfigInvalid) return Output::success({});
        return Output::failure(received.error());
    }
    return Output::success(QJsonDocument::fromJson(payload).object());
}

Assets platformInstaller(const HttpGet& get, const Release& release, const QString& repository,
                         qint64 repositoryId, const QString& productId, const Cancelled& stop)
{
    QJsonObject manifest;
    for (const auto value : release.assets) {
        const auto asset = value.toObject();
        if (asset.value("content_type").toString() != platformManifestMedia) continue;
        if (!manifest.isEmpty()) return Assets::success({});
        manifest = asset;
    }
    if (manifest.isEmpty()) return Assets::success({});
    const auto descriptor = readDescriptor(get, manifest, release, repository, repositoryId, stop);
    if (!descriptor.hasValue()) return Assets::failure(descriptor.error());
    const auto& data = descriptor.value();
    if (data.value("schemaVersion") != QJsonValue(1) || data.value("productId").toString() != productId ||
        data.value("version").toString() != release.version || data.value("kind").toString() != QStringLiteral("installer") ||
        data.value("platform").toString() != QStringLiteral("windows-x64")) return Assets::success({});
    const auto declared = data.value("asset").toObject();
    const auto sha256 = digest(declared.value("sha256").toString());
    const auto size = positiveNumber(declared.value("size"));
    if (sha256.isEmpty() || !size) return Assets::success({});

    QJsonObject selected;
    for (const auto value : release.assets) {
        const auto metadata = value.toObject();
        if (metadata.value("content_type").toString() == platformManifestMedia ||
            metadata.value("state").toString() != QStringLiteral("uploaded") ||
            positiveNumber(metadata.value("size")) != size ||
            metadata.value("digest").toString().compare(QStringLiteral("sha256:") + sha256, Qt::CaseInsensitive) != 0)
            continue;
        if (!selected.isEmpty()) return Assets::success({});
        selected = metadata;
    }
    auto candidate = readAsset(selected, release, repository, repositoryId);
    if (!candidate) return Assets::success({});
    candidate->platform = QStringLiteral("windows-x64");
    return Assets::success({std::move(*candidate)});
}

Assets compatiblePackages(const HttpGet& get, const Release& release, const Link& link, const QString& repository,
                         qint64 repositoryId, const ReleaseQuery& query, const Cancelled& stop)
{
    std::vector<ReleaseAsset> assets;
    QJsonObject descriptorJson;
    for (const auto value : release.assets) {
        const auto asset = value.toObject();
        const auto name = asset.value("name").toString();
        if (name == QStringLiteral("plugin-release.json")) {
            if (!descriptorJson.isEmpty()) return Assets::success({});
            descriptorJson = asset;
        }
        if ((!link.asset.isEmpty() && name != link.asset) || !validPackageName(name)) continue;
        if (auto parsed = readAsset(asset, release, repository, repositoryId)) assets.push_back(std::move(*parsed));
    }

    if (assets.empty()) return Assets::success({});
    if (descriptorJson.isEmpty()) {
        const bool automaticPluginCheck = link.asset.isEmpty() &&
            !query.currentVersion.isEmpty() && !query.workbenchContract.isEmpty();
        if (query.requireDescriptor || automaticPluginCheck) return Assets::success({});
        return Assets::success(std::move(assets));
    }

    const auto descriptor = readDescriptor(get, descriptorJson, release, repository, repositoryId, stop);
    if (!descriptor.hasValue()) return Assets::failure(descriptor.error());
    const auto& data = descriptor.value();
    const auto moduleId = data.value("moduleId").toString();
    const auto version = data.value("version").toString();
    const auto workbenchVersion = data.value("workbenchVersion").toString();
    const auto workbenchContract = data.value("workbenchContract").toString();
    const auto platform = data.value("platform").toString();
    const bool native = platform == QStringLiteral("windows-x64");
    const auto declaredAsset = data.value("asset").toObject();
    const auto name = declaredAsset.value("name").toString();
    const auto sha256 = declaredAsset.value("sha256").toString();
    static const QRegularExpression validId(QStringLiteral("\\A[A-Za-z][A-Za-z0-9_-]*(?:\\.[A-Za-z0-9_-]+)*\\z"));
    static const QRegularExpression validContract(QStringLiteral("\\A[1-9][0-9]{0,7}\\z"));
    if (data.value("schemaVersion") != QJsonValue(1) || moduleId.size() > 128 || !validId.match(moduleId).hasMatch() ||
        version != release.version || workbenchVersion.isEmpty() || stableVersion(workbenchVersion) != workbenchVersion ||
        !validContract.match(workbenchContract).hasMatch() ||
        (!native && platform != QStringLiteral("any")) || (query.requireNative && !native) ||
        (!query.moduleId.isEmpty() && query.moduleId != moduleId) ||
        (!query.workbenchContract.isEmpty() && query.workbenchContract != workbenchContract))
        return Assets::success({});

    const auto selected = std::find_if(assets.begin(), assets.end(), [&](const ReleaseAsset& asset) {
        return asset.name == name && asset.sha256 == sha256;
    });
    if (selected == assets.end()) return Assets::success({});
    selected->moduleId = moduleId;
    selected->workbenchVersion = workbenchVersion;
    selected->workbenchContract = workbenchContract;
    selected->platform = platform;
    return Assets::success({std::move(*selected)});
}
} // namespace

struct Releases::Transport {
    struct Authentication {
        QByteArray token;
        qint64 accountId;
        std::function<void()> onUnauthorized;
    };

    Transport(HttpTransport get, TimeSource now)
        : transport(get ? std::move(get) : HttpTransport(getReleaseResponse)),
          clock(now ? std::move(now) : TimeSource(QDateTime::currentMSecsSinceEpoch)) {}

    HttpResult get(const QUrl& url, const QByteArray& accept, qint64 maxBytes, const Cancelled& stop,
                   const Receive& receive, const QByteArray& ifNoneMatch, const Authentication& auth)
    {
        constexpr qint64 maxWaitSeconds = 24 * 60 * 60;
        const auto host = url.host();
        // request() validates the HTTPS origin before each hop, including redirects.
        const bool api = accept == jsonMedia && host == apiHost;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto shared = retryAt.find(host);
            auto deadline = shared == retryAt.end() ? 0 : shared->second;
            if (api) {
                const auto primary = primaryRetryAt.find(auth.accountId);
                if (primary != primaryRetryAt.end()) deadline = std::max(deadline, primary->second);
            }
            const auto now = clock();
            if (deadline > now) {
                HttpResponse limited;
                limited.status = 429;
                limited.retryAfterSeconds = static_cast<int>((deadline - now + 999) / 1000);
                return HttpResult::failure(responseError(limited));
            }
        }
        const auto bearer = api ? auth.token : QByteArray{};
        auto reply = transport(url, accept, maxBytes, stop, receive, ifNoneMatch, bearer);
        if (!reply.hasValue()) return reply;
        auto& response = reply.value();
        if (response.status == 401 && !bearer.isEmpty() && auth.onUnauthorized) auth.onUnauthorized();

        const auto now = clock();
        const auto resetDelay = response.rateLimitExhausted && response.rateLimitReset > now / 1000
            ? response.rateLimitReset - now / 1000 : 0;
        const bool primaryExhausted = api && response.rateLimitExhausted;
        auto primaryDelay = primaryExhausted ? resetDelay : 0;
        auto sharedDelay = std::max<qint64>(response.retryAfterSeconds, primaryExhausted ? 0 : resetDelay);
        if (response.status == 429 && primaryDelay == 0 && sharedDelay == 0) {
            if (primaryExhausted) primaryDelay = 60;
            else sharedDelay = 60;
        }
        primaryDelay = std::min(maxWaitSeconds, primaryDelay);
        sharedDelay = std::min(maxWaitSeconds, sharedDelay);
        const auto delay = std::max(primaryDelay, sharedDelay);
        if (delay > 0) {
            std::lock_guard<std::mutex> lock(mutex);
            if (primaryDelay > 0) {
                auto& deadline = primaryRetryAt[auth.accountId];
                deadline = std::max(deadline, now + 1000 * primaryDelay);
            }
            if (sharedDelay > 0) {
                auto& deadline = retryAt[host];
                deadline = std::max(deadline, now + 1000 * sharedDelay);
            }
            if (response.status == 403 || response.status == 429)
                response.retryAfterSeconds = static_cast<int>(delay);
        }
        return reply;
    }

    HttpTransport transport;
    TimeSource clock;
    std::mutex mutex;
    std::map<QString, qint64> retryAt;
    std::map<qint64, qint64> primaryRetryAt;
};

struct Releases::State {
    explicit State(std::shared_ptr<Transport> network) : transport(std::move(network)) {}

    Result<JsonResponse> metadata(const HttpGet& get, const QUrl& url, const Cancelled& stop, bool allowMissing = false)
    {
        auto reply = read(get, url, stop);
        if (!reply.hasValue() || reply.value().status != 404 || allowMissing) return reply;
        HttpResponse missing;
        missing.status = 404;
        return Result<JsonResponse>::failure(responseError(missing));
    }

    Result<RepositoryMetadata> repository(const HttpGet& get, const Link& link, qint64 expectedId, const Cancelled& stop)
    {
        using Output = Result<RepositoryMetadata>;
        const auto reply = metadata(get, QUrl(repositoryApi + link.fullName()), stop);
        if (!reply.hasValue()) return Output::failure(reply.error());
        const auto data = reply.value().document.object();
        const auto id = positiveNumber(data.value("id"));
        const auto name = data.value("full_name").toString();
        const auto parts = name.split(QLatin1Char('/'));
        if (id == 0 || parts.size() != 2 || !validOwner(parts[0]) || !validRepository(parts[1]) ||
            data.value("private") != QJsonValue(false) ||
            (data.contains("visibility") && data.value("visibility").toString() != QStringLiteral("public")))
            return Output::failure(failure("github.publicRepositoryRequired"));
        if ((expectedId && expectedId != id) || link.fullName().compare(name, Qt::CaseInsensitive) != 0)
            return Output::failure(failure("github.repositoryChanged"));

        const auto count = data.value("stargazers_count");
        const auto stars = positiveNumber(count);
        const bool validCount = stars > 0 || (count.isDouble() && count.toDouble() == 0);
        return Output::success({name, id, validCount ? std::optional<qint64>{stars} : std::nullopt});
    }

    const std::shared_ptr<Transport> transport;

private:
    using ResultType = Result<JsonResponse>;
    struct Entry {
        JsonResponse response;
        qint64 freshUntil = 0;
        quint64 lastRead = 0;
    };
    struct Fetch {
        std::condition_variable finished;
        std::optional<ResultType> result;
    };

    void erase(const QByteArray& key)
    {
        const auto found = cache.find(key);
        if (found == cache.end()) return;
        cacheBytes -= found->second.response.bytes;
        cache.erase(found);
    }

    void remember(const QByteArray& key, const JsonResponse& response)
    {
        erase(key);
        cache.emplace(key, Entry{response, transport->clock() + freshForMs, ++accessSequence});
        cacheBytes += response.bytes;
        while (cache.size() > maxCacheEntries || cacheBytes > maxCachedMetadata) {
            const auto oldest = std::min_element(cache.begin(), cache.end(), [](const auto& left, const auto& right) {
                return left.second.lastRead < right.second.lastRead;
            });
            cacheBytes -= oldest->second.response.bytes;
            cache.erase(oldest);
        }
    }

    ResultType read(const HttpGet& get, const QUrl& url, const Cancelled& stop)
    {
        const auto key = url.toEncoded();
        std::shared_ptr<Fetch> flight;
        std::optional<JsonResponse> prior;
        for (;;) {
            if (isCancelled(stop)) return ResultType::failure(cancelled());
            std::unique_lock<std::mutex> lock(mutex);
            const auto found = cache.find(key);
            if (found != cache.end() && transport->clock() < found->second.freshUntil) {
                found->second.lastRead = ++accessSequence;
                return ResultType::success(found->second.response);
            }
            const auto active = fetching.find(key);
            if (active == fetching.end()) {
                flight = std::make_shared<Fetch>();
                fetching.emplace(key, flight);
                if (found != cache.end()) prior.emplace(found->second.response);
                break;
            }
            const auto existing = active->second;
            while (!existing->result && !isCancelled(stop))
                existing->finished.wait_for(lock, std::chrono::milliseconds(25));
            if (isCancelled(stop)) return ResultType::failure(cancelled());
            const auto& shared = *existing->result;
            if (shared.hasValue() || shared.error().code != ErrorCode::OperationCancelled) return shared;
        }

        const auto reply = [&]() -> ResultType {
            try {
                return fetchMetadata(get, url, stop, prior);
            } catch (...) {
                return ResultType::failure(failure("github.responseFailed", ErrorCode::ConfigIo));
            }
        }();
        {
            std::lock_guard<std::mutex> lock(mutex);
            flight->result.emplace(reply);
            fetching.erase(key);
            // A failed cache insertion must not block waiters or discard a valid response.
            try {
                if (reply.hasValue() && reply.value().status == 200) remember(key, reply.value());
                else if (reply.hasValue() || reply.error().code == ErrorCode::ConfigInvalid) erase(key);
            } catch (...) {
                erase(key);
            }
        }
        flight->finished.notify_all();
        return reply;
    }

    std::mutex mutex;
    std::map<QByteArray, Entry> cache;
    std::map<QByteArray, std::shared_ptr<Fetch>> fetching;
    quint64 accessSequence = 0;
    qint64 cacheBytes = 0;
};

Releases::Releases(HttpGet get, TimeSource now)
    : Releases(get ? HttpTransport([get = std::move(get)](const auto& url, const auto& accept, auto limit,
                        const auto& stop, const auto& receive, const auto& ifNoneMatch, const auto&) {
                   return get(url, accept, limit, stop, receive, ifNoneMatch);
               }) : HttpTransport{}, std::move(now))
{}

Releases::Releases(HttpTransport transport, TimeSource now)
    : Releases(std::make_shared<Transport>(std::move(transport), std::move(now)), {}, 0, {})
{}

Releases::Releases(std::shared_ptr<Transport> transport, QByteArray token, qint64 accountId,
                   std::function<void()> onUnauthorized)
    : state_(std::make_shared<State>(transport)),
      get_([transport = std::move(transport), auth = Transport::Authentication{std::move(token), accountId,
                std::move(onUnauthorized)}](
                const auto& url, const auto& accept, auto limit, const auto& stop, const auto& receive,
                const auto& ifNoneMatch) {
          return transport->get(url, accept, limit, stop, receive, ifNoneMatch, auth);
      })
{}

std::shared_ptr<Releases> Releases::withCredentials(QByteArray token, qint64 accountId,
                                                    std::function<void()> onUnauthorized) const
{
    return std::shared_ptr<Releases>(new Releases(state_->transport, std::move(token), accountId, std::move(onUnauthorized)));
}

Result<std::vector<ReleaseAsset>> Releases::candidates(const ReleaseQuery& query, const Cancelled& stop) const
{
    return find(query, stop, false);
}

Result<qint64> Releases::repositoryStars(const QString& repository, qint64 repositoryId, const Cancelled& stop) const
{
    using Output = Result<qint64>;
    const auto link = parseLink(QUrl(repository.trimmed(), QUrl::StrictMode), false);
    if (!link || repositoryId < 0)
        return Output::failure(failure("github.invalidLink", ErrorCode::InvalidArgument));
    const auto data = state_->repository(get_, *link, repositoryId, stop);
    if (!data.hasValue()) return Output::failure(data.error());
    if (!data.value().stars) return Output::failure(failure("github.invalidMetadata"));
    return Output::success(*data.value().stars);
}

Result<std::vector<ReleaseAsset>> Releases::find(const ReleaseQuery& query, const Cancelled& stop, bool firstOnly) const
{
    const auto link = parseLink(QUrl(query.link.trimmed(), QUrl::StrictMode));
    const auto installed = stableVersion(query.currentVersion);
    const bool platform = query.kind == ReleaseKind::Platform;
    if (!link || query.repositoryId < 0 || (!query.currentVersion.isEmpty() && installed.isEmpty()) ||
        (platform && (query.repositoryId == 0 || query.productId.isEmpty() || !link->asset.isEmpty())) ||
        (!platform && !link->asset.isEmpty() &&
         (!validPathField(link->asset) || !link->asset.endsWith(QStringLiteral(".pluginpkg"), Qt::CaseInsensitive))))
        return Assets::failure(failure("github.invalidLink", ErrorCode::InvalidArgument));

    const auto repo = state_->repository(get_, *link, query.repositoryId, stop);
    if (!repo.hasValue()) return Assets::failure(repo.error());
    const auto repositoryId = repo.value().id;
    const auto& repository = repo.value().fullName;
    const auto base = repositoryApi + repository + QStringLiteral("/releases");
    std::vector<Release> releases;
    const auto append = [&](const QJsonObject& json) {
        if (auto release = readRelease(json, *link, query, installed)) releases.push_back(std::move(*release));
    };
    if (link->latest || !link->tag.isEmpty()) {
        const auto path = link->latest ? QStringLiteral("/latest") : QStringLiteral("/tags/") + link->tag;
        const auto release = state_->metadata(get_, QUrl(base + path), stop, true);
        if (!release.hasValue()) return Assets::failure(release.error());
        if (release.value().document.isNull()) return Assets::success({});
        if (!release.value().document.isObject()) return Assets::failure(failure("github.invalidMetadata"));
        append(release.value().document.object());
    } else {
        for (int page = 1; page <= maxReleasePages; ++page) {
            QUrl url(base);
            QUrlQuery parameters;
            parameters.addQueryItem(QStringLiteral("per_page"), QStringLiteral("30"));
            parameters.addQueryItem(QStringLiteral("page"), QString::number(page));
            url.setQuery(parameters);
            const auto pageData = state_->metadata(get_, url, stop);
            if (!pageData.hasValue()) return Assets::failure(pageData.error());
            if (!pageData.value().document.isArray()) return Assets::failure(failure("github.invalidMetadata"));
            for (const auto value : pageData.value().document.array()) append(value.toObject());
            if (!pageData.value().next) break;
        }
    }
    std::stable_sort(releases.begin(), releases.end(), [](const Release& lhs, const Release& rhs) {
        return newer(lhs.version, rhs.version);
    });
    std::vector<ReleaseAsset> assets;
    for (const auto& release : releases) {
        auto matches = platform ? platformInstaller(get_, release, repository, repositoryId, query.productId, stop)
                                : compatiblePackages(get_, release, *link, repository, repositoryId, query, stop);
        if (!matches.hasValue()) return matches;
        for (auto& candidate : matches.value()) assets.push_back(std::move(candidate));
        if (firstOnly && !assets.empty()) break;
    }
    return Assets::success(std::move(assets));
}

Result<std::optional<ReleaseAsset>> Releases::resolve(const ReleaseQuery& query, const Cancelled& stop) const
{
    using Output = Result<std::optional<ReleaseAsset>>;
    auto options = find(query, stop, true);
    if (!options.hasValue()) return Output::failure(std::move(options).error());
    if (options.value().empty()) return Output::success({});
    return Output::success(std::move(options.value().front()));
}

Result<void> Releases::download(const ReleaseAsset& asset, const QString& destination, qint64 maxBytes,
                                const Cancelled& stop, const Progress& progress) const
{
    const auto repo = parseLink(QUrl(asset.repository, QUrl::StrictMode));
    const auto link = parseLink(asset.url);
    const auto sha256 = digest(asset.sha256);
    if (!repo || !link || link->tag.isEmpty() || link->asset.isEmpty() || link->asset != asset.name ||
        repo->fullName().compare(link->fullName(), Qt::CaseInsensitive) != 0 || stableVersion(link->tag) != asset.version ||
        asset.version.isEmpty() || sha256.isEmpty() || asset.repositoryId <= 0 || asset.size <= 0 ||
        !QFileInfo(destination).isAbsolute())
        return Result<void>::failure(failure("github.invalidMetadata"));
    if (asset.size > maxBytes) return Result<void>::failure(failure("github.responseTooLarge"));
    if (isCancelled(stop)) return Result<void>::failure(cancelled());

    const QDeadlineTimer deadline(transferBudgetMs);
    const auto interrupted = [&] { return isCancelled(stop) || deadline.hasExpired(); };
    for (int attempt = 1; ; ++attempt) {
        // 每次从已核验的发行 URL 重新获取重定向，暂存文件和摘要都从零开始。
        QSaveFile file(destination);
        if (!file.open(QIODevice::WriteOnly))
            return Result<void>::failure(failure("github.cannotStageDownload", ErrorCode::ConfigIo));
        const auto received = receiveAsset(get_, asset, maxBytes, interrupted, [&](const QByteArray& data) {
            if (file.write(data) == data.size()) return Result<void>::success();
            return Result<void>::failure(failure("github.cannotStageDownload", ErrorCode::ConfigIo));
        }, progress);
        if (isCancelled(stop)) return Result<void>::failure(cancelled());
        if (deadline.hasExpired()) return Result<void>::failure(failure("github.requestTimedOut", ErrorCode::ConfigIo));
        if (!received.hasValue()) {
            if (received.error().phase == requestTimeoutPhase && attempt < maxDownloadAttempts) continue;
            return received;
        }
        if (!file.commit())
            return Result<void>::failure(failure("github.cannotStageDownload", ErrorCode::ConfigIo));
        return Result<void>::success();
    }
}
} // namespace plugin_runtime::github
