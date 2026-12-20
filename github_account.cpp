#include "github_account.hpp"
#include "desktop_text.hpp"

#include <QDeadlineTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QRunnable>
#include <QUrl>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <utility>

#ifdef Q_OS_WIN
#include "winhttp_exchange.hpp"
#include <wincred.h>
#endif

namespace plugin_runtime::github {
namespace {
using State = workbench::GitHubAccountStatus::State;
using BytesResult = Result<QByteArray>;
constexpr int maxAvatarBytes = 256 * 1024;

ErrorInfo failure(const char* key, ErrorCode code = ErrorCode::ConfigIo)
{
    auto error = makeError(code, workspaceText(key).toStdString());
    error.phase = "github-account";
    return error;
}

ErrorInfo cancelled() { return failure("github.cancelled", ErrorCode::OperationCancelled); }

bool matches(const QString& value, const char* pattern)
{
    return QRegularExpression(QString::fromLatin1(pattern)).match(value).hasMatch();
}

bool validToken(const QByteArray& token)
{
    return matches(QString::fromLatin1(token), "\\A[A-Za-z0-9_-]{1,512}\\z");
}

bool validLogin(const QString& login)
{
    return matches(login, "\\A[A-Za-z0-9_-]{1,100}\\z");
}

int seconds(const QJsonObject& value, const char* key)
{
    const auto seconds = value.value(QLatin1String(key)).toInt();
    return seconds >= 1 && seconds <= 24 * 60 * 60 ? seconds : 0;
}

#ifdef Q_OS_WIN
std::wstring credentialTarget(const QString& clientId)
{
    return (QStringLiteral("org.pluginruntime.workspace.extensions/github.com/") + clientId).toStdWString();
}

using StoredAccount = Result<std::shared_ptr<const AccountCredential>>;

StoredAccount readCredential(const QString& clientId)
{
    PCREDENTIALW value = nullptr;
    const auto target = credentialTarget(clientId);
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &value)) {
        if (GetLastError() == ERROR_NOT_FOUND) return StoredAccount::success({});
        return StoredAccount::failure(failure("github.accountCredentialReadFailed"));
    }
    const std::unique_ptr<CREDENTIALW, decltype(&CredFree)> record(value, CredFree);
    const auto bytes = QByteArray::fromRawData(reinterpret_cast<const char*>(record->CredentialBlob),
                                               static_cast<int>(record->CredentialBlobSize));
    const auto data = QJsonDocument::fromJson(bytes).object();
    const auto id = data.value("id").toString().toLongLong();
    const auto login = data.value("login").toString();
    const auto token = data.value("token").toString().toLatin1();
    if (id <= 0 || !validLogin(login) || !validToken(token))
        return StoredAccount::failure(failure("github.accountCredentialReadFailed"));
    return StoredAccount::success(std::make_shared<const AccountCredential>(AccountCredential{id, login, token}));
}

Result<void> writeCredential(const QString& clientId, const AccountCredential& credential)
{
    const auto target = credentialTarget(clientId);
    auto bytes = QJsonDocument(QJsonObject{
        {"id", QString::number(credential.id)}, {"login", credential.login}, {"token", QString::fromLatin1(credential.token)}
    }).toJson(QJsonDocument::Compact);
    CREDENTIALW record{};
    record.Type = CRED_TYPE_GENERIC;
    record.TargetName = const_cast<LPWSTR>(target.c_str());
    record.CredentialBlobSize = static_cast<DWORD>(bytes.size());
    record.CredentialBlob = reinterpret_cast<LPBYTE>(bytes.data());
    record.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&record, 0)) return Result<void>::failure(failure("github.accountCredentialWriteFailed"));
    return Result<void>::success();
}

Result<void> deleteCredential(const QString& clientId)
{
    const auto target = credentialTarget(clientId);
    if (CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND)
        return Result<void>::success();
    return Result<void>::failure(failure("github.accountCredentialDeleteFailed"));
}

BytesResult request(AccountRequest kind, const QByteArray& data, const std::function<bool()>& stop)
{
    QUrl url;
    switch (kind) {
    case AccountRequest::Avatar:
        url = QUrl(QStringLiteral("https://avatars.githubusercontent.com/u/%1?s=128&v=4").arg(QString::fromLatin1(data)));
        break;
    case AccountRequest::User: url = QUrl(QStringLiteral("https://api.github.com/user")); break;
    case AccountRequest::DeviceCode: url = QUrl(QStringLiteral("https://github.com/login/device/code")); break;
    case AccountRequest::AccessToken: url = QUrl(QStringLiteral("https://github.com/login/oauth/access_token")); break;
    }
    return sendAccountHttp(kind, url, data, stop);
}
#else
Result<void> writeCredential(const QString&, const AccountCredential&) { return Result<void>::failure(failure("github.accountUnavailable")); }
Result<void> deleteCredential(const QString&) { return Result<void>::failure(failure("github.accountUnavailable")); }
BytesResult request(AccountRequest, const QByteArray&, const std::function<bool()>&)
{
    return BytesResult::failure(failure("github.accountUnavailable"));
}
#endif
}

#ifdef Q_OS_WIN
BytesResult sendAccountHttp(AccountRequest kind, const QUrl& url, const QByteArray& data, const std::function<bool()>& stop)
{
    const auto transportError = [](DWORD error) {
        return BytesResult::failure(error == ERROR_CANCELLED ? cancelled() : failure("github.accountRequestFailed"));
    };
    const bool isUser = kind == AccountRequest::User;
    const bool isAvatar = kind == AccountRequest::Avatar;
    const bool isForm = !isUser && !isAvatar;
    WinHttpExchange exchange(stop);
    auto error = exchange.open(url, L"WorkspaceExtensions GitHub Account/1", isForm ? L"POST" : L"GET", {5000, 5000});
    if (error != ERROR_SUCCESS) return transportError(error);

    const auto headers = isUser
        ? QStringLiteral("Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n"
                         "Authorization: Bearer %1\r\n").arg(QString::fromLatin1(data))
        : isAvatar ? QStringLiteral("Accept: image/*\r\n")
                   : QStringLiteral("Accept: application/json\r\nContent-Type: application/x-www-form-urlencoded\r\n");
    error = exchange.send(headers.toStdWString(), isForm ? data : QByteArray{});
    if (error != ERROR_SUCCESS) return transportError(error);

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(exchange.handle(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX))
        return transportError(GetLastError());
    if (status != 200 && (!isForm || status != 400)) return BytesResult::failure(failure("github.accountRequestFailed"));

    QByteArray bytes;
    const auto maxBytes = isAvatar ? maxAvatarBytes : 64 * 1024;
    const QDeadlineTimer readDeadline(15000);
    while (!readDeadline.hasExpired()) {
        DWORD size = 0;
        error = exchange.read(size, maxBytes - bytes.size() + 1);
        if (error != ERROR_SUCCESS) return transportError(error);
        if (size == 0) return BytesResult::success(std::move(bytes));
        if (static_cast<int>(size) > maxBytes - bytes.size())
            return BytesResult::failure(failure("github.accountResponseInvalid"));
        bytes.append(exchange.data(), static_cast<int>(size));
    }
    return BytesResult::failure(failure("github.accountRequestFailed"));
}
#endif

struct Account::Identity {
    std::shared_ptr<const AccountCredential> credential;
    QByteArray avatar;
};

struct Account::Attempt {
    explicit Attempt(bool confirm) : requireConfirmation(confirm) {}

    std::atomic_bool stopped{false};
    const bool requireConfirmation;
    QString userCode;
    QByteArray deviceCode;
    QDeadlineTimer deadline;
    int interval = 0;
    std::shared_ptr<Identity> candidate;
};

Account::Account(QString clientId, std::function<void()> changed, AccountTransport transport)
    : changed_(std::move(changed)), transport_(transport ? std::move(transport) : request)
{
#ifdef Q_OS_WIN
    if (matches(clientId, "\\A[A-Za-z0-9_.-]{1,128}\\z")) {
        clientId_ = std::move(clientId);
        auto stored = readCredential(clientId_);
        if (stored.hasValue()) {
            if (auto credential = std::move(stored).value())
                active_ = std::make_shared<Identity>(Identity{std::move(credential), {}});
        } else {
            error_ = QString::fromStdString(stored.error().message);
        }
    }
#else
    Q_UNUSED(clientId);
#endif
    // Avatar downloads can run while the device authorization waits for GitHub.
    worker_.setMaxThreadCount(2);
    pollTimer_.setSingleShot(true);
    pollTimer_.setTimerType(Qt::PreciseTimer);
    connect(&pollTimer_, &QTimer::timeout, this, [this] { poll(); });
    if (active_) fetchAvatar(active_);
}

Account::~Account()
{
    clearAttempt();
    active_.reset();
    worker_.waitForDone();
}

workbench::GitHubAccountStatus Account::status() const
{
    if (clientId_.isEmpty()) return {};
    if (attempt_) return {State::Authorizing, active_ ? active_->credential->login : QString{}, attempt_->userCode, {}};
    if (active_) return {State::Connected, active_->credential->login, {}, error_};
    return {State::Disconnected, {}, {}, error_};
}

workbench::GitHubAccountProfile Account::profile() const
{
    workbench::GitHubAccountProfile profile;
    if (active_) profile.avatar = active_->avatar;
    if (attempt_ && attempt_->candidate) {
        profile.pendingLogin = attempt_->candidate->credential->login;
        profile.pendingAvatar = attempt_->candidate->avatar;
    }
    return profile;
}

std::shared_ptr<const AccountCredential> Account::credential() const
{
    return active_ ? active_->credential : nullptr;
}

Result<void> Account::begin(bool requireConfirmation)
{
    if (clientId_.isEmpty()) return Result<void>::failure(failure("github.accountUnavailable"));
    if (attempt_ || (active_ && !requireConfirmation)) return Result<void>::success();

    error_.clear();
    attempt_ = std::make_shared<Attempt>(requireConfirmation);
    send(AccountRequest::DeviceCode, "client_id=" + QUrl::toPercentEncoding(clientId_) + "&scope=");
    notify();
    return Result<void>::success();
}

Result<void> Account::confirm()
{
    if (!attempt_ || !attempt_->candidate)
        return Result<void>::failure(failure("github.accountNoSelection", ErrorCode::ConfigConflict));

    const auto& candidate = attempt_->candidate;
    auto stored = writeCredential(clientId_, *candidate->credential);
    if (!stored.hasValue()) {
        fail(stored.error());
        return stored;
    }
    active_ = std::move(attempt_->candidate);
    clearAttempt();
    error_.clear();
    notify();
    return Result<void>::success();
}

void Account::cancel()
{
    if (!attempt_) return;
    clearAttempt();
    notify();
}

Result<void> Account::disconnect()
{
    if (clientId_.isEmpty()) return Result<void>::failure(failure("github.accountUnavailable"));
    clearAttempt();
    auto removed = deleteCredential(clientId_);
    if (removed.hasValue()) {
        active_.reset();
        error_.clear();
    } else {
        error_ = QString::fromStdString(removed.error().message);
    }
    notify();
    return removed;
}

void Account::invalidate(const std::shared_ptr<const AccountCredential>& rejected)
{
    if (!active_ || active_->credential != rejected) return;
    const auto removed = deleteCredential(clientId_);
    active_.reset();
    error_ = removed.hasValue() ? workspaceText("github.accountRevoked") : QString::fromStdString(removed.error().message);
    notify();
}

void Account::send(AccountRequest request, QByteArray data)
{
    worker_.start(QRunnable::create([this, attempt = attempt_, request, data = std::move(data)]() mutable {
        const auto stopped = [&attempt] { return attempt->stopped.load(); };
        if (stopped()) return;
        auto response = transport_(request, data, stopped);
        if (stopped()) return;
        QMetaObject::invokeMethod(this, [this, attempt, request, response = std::move(response), data = std::move(data)]() mutable {
            if (attempt == attempt_) receive(request, std::move(response), std::move(data));
        }, Qt::QueuedConnection);
    }));
}

void Account::fetchAvatar(const std::shared_ptr<Identity>& identity)
{
    worker_.start(QRunnable::create([this, waiting = std::weak_ptr<Identity>(identity), id = identity->credential->id] {
        const auto stopped = [&waiting] { return waiting.expired(); };
        if (stopped()) return;
        auto reply = transport_(AccountRequest::Avatar, QByteArray::number(id), stopped);
        if (!reply.hasValue() || reply.value().isEmpty() || reply.value().size() > maxAvatarBytes || stopped()) return;
        QMetaObject::invokeMethod(this, [this, waiting, avatar = std::move(reply).value()]() mutable {
            if (const auto current = waiting.lock()) {
                current->avatar = std::move(avatar);
                notify();
            }
        }, Qt::QueuedConnection);
    }));
}

void Account::receive(AccountRequest request, Result<QByteArray> response, QByteArray data)
{
    if (!response.hasValue()) return fail(response.error());
    const auto document = QJsonDocument::fromJson(response.value());
    if (!document.isObject()) return fail(failure("github.accountResponseInvalid"));
    const auto json = document.object();
    const auto remoteError = json.value("error").toString();
    if (request == AccountRequest::DeviceCode && remoteError.isEmpty()) {
        const auto userCode = json.value("user_code").toString();
        const auto deviceCode = json.value("device_code").toString();
        const auto expires = seconds(json, "expires_in");
        const auto interval = seconds(json, "interval");
        if (json.value("verification_uri").toString() != QStringLiteral("https://github.com/login/device") ||
            !matches(userCode, "\\A[A-Z0-9]{4}-[A-Z0-9]{4}\\z") ||
            !matches(deviceCode, "\\A[A-Za-z0-9_-]{1,512}\\z") || !expires || !interval)
            return fail(failure("github.accountResponseInvalid"));
        attempt_->userCode = userCode;
        attempt_->deviceCode = deviceCode.toLatin1();
        attempt_->deadline = QDeadlineTimer(expires * 1000, Qt::PreciseTimer);
        attempt_->interval = interval;
        schedulePoll();
        notify();
        return;
    }
    if (request == AccountRequest::AccessToken) {
        if (remoteError == QStringLiteral("authorization_pending")) return schedulePoll();
        if (remoteError == QStringLiteral("slow_down")) {
            attempt_->interval = std::max(attempt_->interval + 5, seconds(json, "interval"));
            return schedulePoll();
        }
        if (remoteError == QStringLiteral("expired_token")) return fail(failure("github.accountExpired"));
        if (remoteError == QStringLiteral("access_denied")) return fail(failure("github.accountDenied"));
        if (remoteError.isEmpty()) {
            auto token = json.value("access_token").toString().toLatin1();
            const auto scope = json.value("scope");
            if (!validToken(token) || json.value("token_type").toString().compare(QLatin1String("bearer"), Qt::CaseInsensitive) != 0 ||
                (!scope.isUndefined() && (!scope.isString() || !scope.toString().isEmpty())))
                return fail(failure("github.accountResponseInvalid"));
            send(AccountRequest::User, std::move(token));
            return;
        }
    }
    if (request == AccountRequest::User) {
        const auto id = json.value("id").toDouble();
        const auto login = json.value("login").toString();
        if (id <= 0 || id > 9007199254740991.0 || std::trunc(id) != id || !validLogin(login))
            return fail(failure("github.accountResponseInvalid"));
        auto credential = std::make_shared<const AccountCredential>(AccountCredential{static_cast<qint64>(id), login, std::move(data)});
        attempt_->candidate = std::make_shared<Identity>(Identity{std::move(credential), {}});
        fetchAvatar(attempt_->candidate);
        if (attempt_->requireConfirmation) {
            attempt_->userCode.clear();
            attempt_->deviceCode.clear();
            notify();
        } else {
            (void)confirm();
        }
        return;
    }
    fail(failure("github.accountRequestFailed"));
}

void Account::poll()
{
    if (attempt_->deadline.hasExpired()) return fail(failure("github.accountExpired"));
    send(AccountRequest::AccessToken, "client_id=" + QUrl::toPercentEncoding(clientId_) +
        "&device_code=" + attempt_->deviceCode + "&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code");
}

void Account::schedulePoll()
{
    const auto wait = std::min(attempt_->deadline.remainingTime(), 1000 * qint64(attempt_->interval));
    if (wait <= 0) return fail(failure("github.accountExpired"));
    pollTimer_.start(static_cast<int>(wait));
}

void Account::clearAttempt()
{
    pollTimer_.stop();
    if (attempt_) attempt_->stopped = true;
    attempt_.reset();
}

void Account::fail(ErrorInfo error)
{
    clearAttempt();
    error_ = QString::fromStdString(error.message);
    notify();
}

void Account::notify()
{
    if (changed_) changed_();
}
}
