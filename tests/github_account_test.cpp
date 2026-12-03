#include "loopback_http_server.hpp"
#include "github_account.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>
#include <QUuid>
#include <atomic>
#include <future>
#include <iostream>
#include <stdexcept>

using namespace plugin_runtime;
using namespace plugin_runtime::github;
using State = workbench::GitHubAccountStatus::State;

namespace {
using Response = Result<QByteArray>;

Response json(const QJsonObject& object)
{
    return Response::success(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class Predicate>
void until(Predicate ready, const char* message)
{
    const QDeadlineTimer deadline(8000);
    while (!ready() && !deadline.hasExpired()) {
        QCoreApplication::processEvents();
        QThread::msleep(10);
    }
    check(ready(), message);
}

void testTokenForm()
{
    LoopbackHttpServer server;
    const auto url = server.url(QStringLiteral("/login/oauth/access_token"));
    const QByteArray form = "client_id=plugin_runtime-test&device_code=test-code&"
                            "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code";
    auto response = std::async(std::launch::async, [&] {
        return sendAccountHttp(AccountRequest::AccessToken, url, form, [] { return false; });
    });
    const auto request = server.receiveRequest(form.size());
    const QByteArray pending = R"({"error":"authorization_pending"})";
    server.send("HTTP/1.1 400 Bad Request\r\nContent-Type: application/json\r\nContent-Length: " +
                QByteArray::number(pending.size()) + "\r\n\r\n" + pending);
    const auto received = response.get();
    check(request.startsWith("POST /login/oauth/access_token ") &&
          request.toLower().contains("\r\ncontent-type: application/x-www-form-urlencoded\r\n") &&
          request.mid(request.indexOf("\r\n\r\n") + 4) == form,
          "WinHTTP sends the encoded OAuth token form as a POST");
    check(received.hasValue() && received.value() == pending,
          "OAuth polling receives the JSON body of an HTTP 400 response");
}

enum class AvatarResponse { Complete, NoHeaders, PartialBody };

void testRestoredAvatar(const QString& clientId, AvatarResponse response)
{
    LoopbackHttpServer server;
    const auto url = server.url(QStringLiteral("/u/84"));
    std::atomic_bool cancelled{false};
    int notifications = 0;
    auto restored = std::make_unique<Account>(clientId, [&] { ++notifications; },
        [&](AccountRequest kind, const QByteArray& data, const std::function<bool()>& stop) {
            if (kind != AccountRequest::Avatar || data != "84")
                return Response::failure(makeError(ErrorCode::ConfigIo, "Expected restored avatar request"));
            auto result = sendAccountHttp(kind, url, data, stop);
            cancelled = !result.hasValue() && result.error().code == ErrorCode::OperationCancelled;
            return result;
        });
    check(restored->status().state == State::Connected, "restoring the saved test account starts connected");
    const auto request = server.receiveRequest();
    check(request.startsWith("GET /u/84 ") && !request.toLower().contains("authorization:"),
          "public avatar GET carries no account token");

    const QByteArray avatar(130 * 1024, 'a');
    if (response != AvatarResponse::NoHeaders) {
        server.send("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(avatar.size()) + "\r\n\r\n");
        server.send(response == AvatarResponse::Complete ? avatar : avatar.left(128));
    }
    if (response == AvatarResponse::Complete) {
        until([&] { return restored->profile().avatar == avatar; }, "WinHTTP delivers the entire avatar");
        return;
    }

    // Keep the peer open with the response unfinished for the entire shutdown.
    const int beforeShutdown = notifications;
    QElapsedTimer shutdown;
    shutdown.start();
    restored.reset();
    const auto elapsedMs = shutdown.elapsed();
    std::cout << "Restored account shutdown with "
              << (response == AvatarResponse::NoHeaders ? "no response headers" : "an incomplete body")
              << ": " << elapsedMs << " ms\n";
    check(elapsedMs < 1500, "closing a restored account waited for a network timeout");
    check(cancelled, "account shutdown completed before the outstanding avatar request was cancelled");
    QCoreApplication::processEvents();
    check(notifications == beforeShutdown, "a cancelled avatar notified the owner after shutdown");
}

void testAccount(const QString& clientId)
{
    std::atomic_int deviceRequests{0}, tokenRequests{0}, userRequests{0};
    std::atomic_bool validRequests{true}, otherAccount{false}, deny{false};
    const AccountTransport transport = [&](AccountRequest request, const QByteArray& data,
                                           const std::function<bool()>&) -> Response {
        switch (request) {
        case AccountRequest::DeviceCode:
            if (data != "client_id=" + clientId.toLatin1() + "&scope=") validRequests = false;
            ++deviceRequests;
            return json({{"device_code", "plugin_runtime_test_device"}, {"user_code", "LINK-TEST"},
                {"verification_uri", "https://github.com/login/device"}, {"expires_in", 30}, {"interval", 1}});
        case AccountRequest::AccessToken:
            if (!data.contains("device_code=plugin_runtime_test_device") ||
                !data.contains("grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code")) validRequests = false;
            if (++tokenRequests == 1) return json({{"error", "authorization_pending"}});
            if (deny) return json({{"error", "access_denied"}});
            return json({{"access_token", otherAccount ? "plugin_runtime_other_token" : "plugin_runtime_test_token"},
                         {"token_type", "bearer"}, {"scope", ""}});
        case AccountRequest::User:
            if (data != (otherAccount ? "plugin_runtime_other_token" : "plugin_runtime_test_token")) validRequests = false;
            ++userRequests;
            return json({{"id", otherAccount ? 84 : 42}, {"login", otherAccount ? "example-other_octo" : "example-user"}});
        case AccountRequest::Avatar:
            if (data == "42") return Response::success("first-avatar");
            if (data == "84") return Response::success("other-avatar");
            validRequests = false;
            break;
        }
        return Response::failure(makeError(ErrorCode::ConfigIo, "Unexpected account request"));
    };

    Account unavailable({}, {});
    check(unavailable.status().state == State::Unavailable && !unavailable.begin().hasValue(),
          "account remains unavailable without an OAuth Client ID");

    std::shared_ptr<const AccountCredential> previous;
    {
        int notifications = 0;
        Account account(clientId, [&] { ++notifications; }, transport);
        check(account.status().state == State::Disconnected, "initial status must be disconnected");
        check(account.begin().hasValue(), "first authorization is admitted");
        until([&] { return !account.status().userCode.isEmpty(); }, "device code is shown");
        check(account.begin().hasValue(), "duplicate authorization uses the current attempt");
        account.cancel();
        check(account.status().state == State::Disconnected && account.status().userCode.isEmpty(),
              "cancellation clears the displayed code");

        check(account.begin().hasValue(), "authorization can restart after cancellation");
        until([&] { return account.status().state != State::Authorizing; }, "authorization and user identity verification finish");
        check(account.status().state == State::Connected && account.status().login == "example-user",
              "the connected status publishes the verified account name");
        previous = account.credential();
        check(previous && previous->id == 42 && previous->token == "plugin_runtime_test_token", "authentication has an account identity");
        check(validRequests && deviceRequests == 2 && tokenRequests == 2 && userRequests == 1 && notifications >= 5,
              "requests use public scopes and only poll the active attempt");
        until([&] { return account.profile().avatar == "first-avatar"; }, "active account receives its avatar");

        otherAccount = true;
        check(account.begin(true).hasValue(), "an active account can choose a different account");
        until([&] { return account.profile().pendingAvatar == "other-avatar"; }, "the candidate profile arrives for review");
        check(account.status().state == State::Authorizing && account.status().login == "example-user" &&
              account.status().userCode.isEmpty() && account.profile().avatar == "first-avatar" &&
              account.profile().pendingLogin == "example-other_octo" && account.credential() == previous,
              "review preserves the active profile until confirmation");
        account.cancel();
        check(account.status().state == State::Connected && account.credential() == previous &&
              account.profile().pendingLogin.isEmpty() && !account.confirm().hasValue(),
              "cancelling review discards the candidate without signing out");

        deny = true;
        check(account.begin(true).hasValue(), "review can restart after cancellation");
        until([&] { return account.status().state == State::Connected; }, "GitHub denial concludes the attempt");
        check(account.credential() == previous && !account.status().error.isEmpty(),
              "failed authorization leaves the old credential and publishes the error");

        deny = false;
        check(account.begin(true).hasValue(), "a later attempt can be successful");
        until([&] { return account.profile().pendingAvatar == "other-avatar"; }, "candidate can be selected again");
        check(account.confirm().hasValue(), "verified candidate can be confirmed");
        check(account.status().state == State::Connected && account.status().login == "example-other_octo" &&
              account.profile().avatar == "other-avatar" && account.profile().pendingLogin.isEmpty() &&
              account.credential()->id == 84 && account.credential()->token == "plugin_runtime_other_token",
              "confirmation replaces the credential and avatar together");
        check(validRequests, "avatar requests use only the verified ID");
    }

    testRestoredAvatar(clientId, AvatarResponse::Complete);
    testRestoredAvatar(clientId, AvatarResponse::NoHeaders);
    testRestoredAvatar(clientId, AvatarResponse::PartialBody);

    {
        Account restored(clientId, {}, transport);
        check(restored.status().state == State::Connected && restored.status().login == "example-other_octo",
              "the selected credential survives the account session");
        until([&] { return restored.profile().avatar == "other-avatar"; }, "legacy credential fields suffice to restore avatar");
        const auto active = restored.credential();
        restored.invalidate(previous);
        check(restored.credential() == active, "an obsolete unauthorized response cannot disconnect a new session");
        restored.invalidate(active);
        check(restored.status().state == State::Disconnected && !restored.credential() && !restored.status().error.isEmpty(),
              "an unauthorized response for this session clears the credential and reports revocation");
    }
    Account revoked(clientId, {}, transport);
    check(!revoked.credential(), "a revoked credential cannot be restored");
    check(revoked.disconnect().hasValue(), "sign-out is idempotent");
    check(revoked.begin(true).hasValue(), "the disconnected account supports explicit review too");
    until([&] { return !revoked.profile().pendingLogin.isEmpty(); }, "identity is available for explicit first-time review");
    Account beforeConfirmation(clientId, {}, transport);
    check(!revoked.credential() && !beforeConfirmation.credential(), "review alone grants no active or saved credential");
    check(revoked.confirm().hasValue() && revoked.credential()->id == 84, "confirmed review activates the first credential");
    check(revoked.disconnect().hasValue(), "sign-out clears the confirmed credential");
}
}

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    const auto clientId = QStringLiteral("PluginRuntimeTest-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    try {
        testTokenForm();
        testAccount(clientId);
    } catch (const std::exception& error) {
        Account cleanup(clientId, {}, [](AccountRequest, const QByteArray&, const std::function<bool()>&) {
            return Response::failure(makeError(ErrorCode::OperationCancelled, "Test cleanup"));
        });
        cleanup.disconnect();
        std::cerr << error.what() << '\n';
        return 1;
    }
}
