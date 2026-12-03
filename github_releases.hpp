#pragma once

#include <plugin_runtime/result.hpp>
#include <QByteArray>
#include <QString>
#include <QUrl>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace plugin_runtime::github {
struct ReleaseAsset {
    QString repository, version, name, sha256;
    qint64 repositoryId = 0, size = 0;
    QUrl url;
    QString moduleId, workbenchVersion, workbenchContract, platform;
    QString markdown;
};

enum class ReleaseKind { Plugin, Platform };

struct ReleaseQuery {
    QString link, currentVersion;
    qint64 repositoryId = 0;
    ReleaseKind kind = ReleaseKind::Plugin;
    QString moduleId, workbenchContract;
    bool requireImmutable = false, requireDescriptor = false, requireNative = false;
    QString productId;
};

using Cancelled = std::function<bool()>;
using Progress = std::function<void(qint64 received, qint64 total)>;
using Receive = std::function<Result<void>(const QByteArray&)>;

struct HttpResponse {
    int status = 0;
    QUrl redirect;
    QByteArray links;
    int retryAfterSeconds = 0;
    QByteArray etag;
    qint64 rateLimitReset = 0;
    bool rateLimitExhausted = false;
    QUrl responseUrl;
};

// Only a successful response streams data to the receiver. Redirects are returned to the client for validation.
using HttpGet = std::function<Result<HttpResponse>(const QUrl&, const QByteArray& accept, qint64 maxBytes,
                                                   const Cancelled&, const Receive&, const QByteArray& ifNoneMatch)>;
using HttpTransport = std::function<Result<HttpResponse>(const QUrl&, const QByteArray& accept, qint64 maxBytes,
    const Cancelled&, const Receive&, const QByteArray& ifNoneMatch, const QByteArray& bearer)>;
// The release client validates the destination before each native request, including redirects.
Result<HttpResponse> getReleaseResponse(const QUrl& url, const QByteArray& accept, qint64 limit,
                                        const Cancelled& stop, const Receive& receive,
                                        const QByteArray& ifNoneMatch, const QByteArray& bearer);
using TimeSource = std::function<qint64()>; // UTC Unix milliseconds.

class Releases {
public:
    explicit Releases(HttpGet get = {}, TimeSource now = {});
    Releases(HttpTransport transport, TimeSource now);

    // Workers retain their request identity and report a rejected bearer to the owner.
    std::shared_ptr<Releases> withCredentials(QByteArray token, qint64 accountId,
                                              std::function<void()> onUnauthorized = {}) const;

    Result<std::vector<ReleaseAsset>> candidates(const ReleaseQuery&, const Cancelled& = {}) const;
    Result<std::optional<ReleaseAsset>> resolve(const ReleaseQuery&, const Cancelled& = {}) const;
    Result<qint64> repositoryStars(const QString& repository, qint64 repositoryId, const Cancelled& = {}) const;

    // The caller owns the destination and its containing staging directory. No file is committed until verified.
    Result<void> download(const ReleaseAsset&, const QString& destination, qint64 maxBytes,
                          const Cancelled& = {}, const Progress& = {}) const;

private:
    struct State;
    struct Transport;
    Releases(std::shared_ptr<Transport> transport, QByteArray token, qint64 accountId,
             std::function<void()> onUnauthorized);
    Result<std::vector<ReleaseAsset>> find(const ReleaseQuery&, const Cancelled&, bool firstOnly) const;
    std::shared_ptr<State> state_;
    HttpGet get_;
};
} // namespace plugin_runtime::github
