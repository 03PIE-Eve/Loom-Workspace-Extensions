#pragma once

#include "github_account_service.hpp"

#include <QByteArray>
#include <QObject>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

namespace plugin_runtime::github {
struct AccountCredential {
    qint64 id = 0;
    QString login;
    QByteArray token;
};

enum class AccountRequest { DeviceCode, AccessToken, User, Avatar };
/** @brief HTTP 拒绝与连接失败分开传递，只有身份接口的 401 能证实凭据失效。 */
struct AccountReply {
    QByteArray body;
    int status = 200;
};
using AccountResult = Result<AccountReply>;
using AccountTransport = std::function<AccountResult(AccountRequest, const QByteArray&,
                                                     const std::function<bool()>&)>;
#ifdef Q_OS_WIN
AccountResult sendAccountHttp(AccountRequest kind, const QUrl& url, const QByteArray& data,
                              const std::function<bool()>& stop);
#endif

// All state transitions occur on the owner thread. Workers only receive immutable request data.
class Account final : public QObject {
public:
    Account(QString clientId, std::function<void()> changed, AccountTransport transport = {});
    ~Account() override;

    workbench::GitHubAccountStatus status() const;
    workbench::GitHubAccountProfile profile() const;
    std::shared_ptr<const AccountCredential> credential() const;
    Result<void> begin(bool requireConfirmation = false);
    Result<void> confirm();
    void cancel();
    Result<void> disconnect();
    /** @brief 发布查询被拒后，在当前登录上合并身份复核，不直接删除凭据。 */
    void verifyRejection(const std::shared_ptr<const AccountCredential>& rejected);

private:
    struct Attempt;
    struct Identity;
    void send(AccountRequest request, QByteArray data);
    void receive(AccountRequest request, AccountResult response, QByteArray data);
    Result<void> removeLogin(bool revoked);
    void fetchAvatar(const std::shared_ptr<Identity>& identity);
    void poll();
    void schedulePoll();
    void clearAttempt();
    void fail(ErrorInfo error);
    void notify();

    QString clientId_;
    std::function<void()> changed_;
    AccountTransport transport_;
    std::shared_ptr<Attempt> attempt_;
    std::shared_ptr<Identity> active_;
    QString error_;
    QTimer pollTimer_;
    QThreadPool worker_;
};
}
