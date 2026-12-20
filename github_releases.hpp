/** @file github_releases.hpp
 * @brief 扩展归档和平台安装器的发行查询、来源约束及校验下载。
 */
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
/** @brief 已核对仓库身份、版本及校验信息的可下载资产。 */
struct ReleaseAsset {
    QString repository, version, name, sha256;
    qint64 repositoryId = 0, size = 0;
    QUrl url;
    QString moduleId, workbenchVersion, workbenchContract, platform;
    QString markdown;
};

enum class ReleaseKind { Plugin, Platform };

/** @brief 插件查询可限定模块和工作台契约，平台查询使用独立产品标识。 */
struct ReleaseQuery {
    QString link, currentVersion;
    qint64 repositoryId = 0;
    ReleaseKind kind = ReleaseKind::Plugin;
    QString moduleId = {}, workbenchContract = {};
    bool requireImmutable = false, requireDescriptor = false, requireNative = false;
    QString productId = {};
};

using Cancelled = std::function<bool()>;
using Progress = std::function<void(qint64 received, qint64 total)>;
using Receive = std::function<Result<void>(const QByteArray&)>;

/** @brief 传输层的超时标记。调用方可区分超时和其他 I/O 失败，无需解析本地化消息。 */
inline constexpr char requestTimeoutPhase[] = "github-releases.timeout";

/** @brief 请求结果及缓存、重定向和限流信息。 */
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

// 仅成功响应可向接收方传输数据，重定向交还客户端校验。
using HttpGet = std::function<Result<HttpResponse>(const QUrl&, const QByteArray& accept, qint64 maxBytes,
                                                   const Cancelled&, const Receive&, const QByteArray& ifNoneMatch)>;
using HttpTransport = std::function<Result<HttpResponse>(const QUrl&, const QByteArray& accept, qint64 maxBytes,
    const Cancelled&, const Receive&, const QByteArray& ifNoneMatch, const QByteArray& bearer)>;
/** @brief 发行客户端在每次请求前核验目标，包括重定向目的地。 */
Result<HttpResponse> getReleaseResponse(const QUrl& url, const QByteArray& accept, qint64 limit,
                                        const Cancelled& stop, const Receive& receive,
                                        const QByteArray& ifNoneMatch, const QByteArray& bearer);
using TimeSource = std::function<qint64()>; // UTC 毫秒时间戳。

/** @brief 以固定请求身份执行发行查询和资产校验。 */
class Releases {
public:
    /** @brief 允许注入无需凭据的请求接口和时钟。 */
    explicit Releases(HttpGet get = {}, TimeSource now = {});
    /** @brief 使用支持凭据的传输接口。 */
    Releases(HttpTransport transport, TimeSource now);

    /** @brief 已在运行的任务保留原身份，由持有者接收凭据失效通知。 */
    std::shared_ptr<Releases> withCredentials(QByteArray token, qint64 accountId,
                                              std::function<void()> onUnauthorized = {}) const;

    /** @brief 枚举满足身份和版本约束的候选。 */
    Result<std::vector<ReleaseAsset>> candidates(const ReleaseQuery&, const Cancelled& = {}) const;
    /** @brief 返回首个匹配的发行资产，未发现时成功返回空值。 */
    Result<std::optional<ReleaseAsset>> resolve(const ReleaseQuery&, const Cancelled& = {}) const;
    /** @brief 校验仓库数字身份后读取收藏数。 */
    Result<qint64> repositoryStars(const QString& repository, qint64 repositoryId, const Cancelled& = {}) const;

    /** @brief 调用方持有暂存目录和目标路径，校验通过后才提交文件。 */
    Result<void> download(const ReleaseAsset&, const QString& destination, qint64 maxBytes,
                          const Cancelled& = {}, const Progress& = {}) const;

private:
    struct State;
    struct Transport;
    /** @brief 复用原传输实现，以指定账户构造新客户端。 */
    Releases(std::shared_ptr<Transport> transport, QByteArray token, qint64 accountId,
             std::function<void()> onUnauthorized);
    /** @brief 按候选枚举或首项匹配策略查询发布信息。 */
    Result<std::vector<ReleaseAsset>> find(const ReleaseQuery&, const Cancelled&, bool firstOnly) const;
    std::shared_ptr<State> state_;
    HttpGet get_;
};
} // namespace plugin_runtime::github
