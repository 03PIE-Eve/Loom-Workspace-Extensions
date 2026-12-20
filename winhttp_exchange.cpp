#include "winhttp_exchange.hpp"

#include <utility>

namespace plugin_runtime::github {
WinHttpExchange::WinHttpExchange(std::function<bool()> stop) : stop_(std::move(stop)) {}

WinHttpExchange::~WinHttpExchange()
{
    request_.reset();
    connection_.reset();
    session_.reset();
    // Windows may still be using the read/write buffers or executing code in this DLL.
    if (drained_) WaitForSingleObject(drained_.get(), INFINITE);
}

DWORD WinHttpExchange::open(const QUrl& url, const wchar_t* agent, const wchar_t* method, Timeouts timeouts)
{
    if (stop_ && stop_()) return ERROR_CANCELLED;
    ready_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!ready_) return GetLastError();
    session_.reset(WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC));
    if (!session_) return GetLastError();
    Event notification(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    if (!notification) return GetLastError();
    HANDLE drained = notification.get();
    if (!WinHttpSetOption(session_.get(), WINHTTP_OPTION_UNLOAD_NOTIFY_EVENT, &drained, sizeof(drained)))
        return GetLastError();
    drained_ = std::move(notification);
    const int setup = timeouts.setupMs;
    if (!WinHttpSetTimeouts(session_.get(), setup, setup, setup, timeouts.receiveMs)) return GetLastError();

    const bool secure = url.scheme() == QLatin1String("https");
    const auto host = url.host().toStdWString();
    const auto port = static_cast<INTERNET_PORT>(url.port(secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT));
    connection_.reset(WinHttpConnect(session_.get(), host.c_str(), port, 0));
    if (!connection_) return GetLastError();
    auto path = url.path(QUrl::FullyEncoded);
    if (url.hasQuery()) path += QLatin1Char('?') + url.query(QUrl::FullyEncoded);
    request_.reset(WinHttpOpenRequest(connection_.get(), method, path.toStdWString().c_str(), nullptr,
                                      WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                      WINHTTP_FLAG_ESCAPE_DISABLE | (secure ? WINHTTP_FLAG_SECURE : 0)));
    if (!request_) return GetLastError();
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(handle(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled))) return GetLastError();
    constexpr DWORD flags = WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE | WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE |
                            WINHTTP_CALLBACK_FLAG_READ_COMPLETE | WINHTTP_CALLBACK_FLAG_REQUEST_ERROR;
    if (WinHttpSetStatusCallback(handle(), completed, flags, 0) == WINHTTP_INVALID_STATUS_CALLBACK) return GetLastError();
    return ERROR_SUCCESS;
}

void CALLBACK WinHttpExchange::completed(HINTERNET, DWORD_PTR context, DWORD status, void* info, DWORD size)
{
    auto& exchange = *reinterpret_cast<WinHttpExchange*>(context);
    exchange.error_ = status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR
        ? static_cast<WINHTTP_ASYNC_RESULT*>(info)->dwError : ERROR_SUCCESS;
    exchange.bytes_ = status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE ? size : 0;
    SetEvent(exchange.ready_.get());
}

DWORD WinHttpExchange::await(BOOL started)
{
    if (!started) return GetLastError();
    for (;;) {
        if (stop_ && stop_()) return ERROR_CANCELLED;
        const auto result = WaitForSingleObject(ready_.get(), stop_ ? 50 : INFINITE);
        if (result == WAIT_OBJECT_0) return error_;
        if (result != WAIT_TIMEOUT) return GetLastError();
    }
}

DWORD WinHttpExchange::send(const std::wstring& headers, const QByteArray& body)
{
    if (!WinHttpAddRequestHeaders(handle(), headers.c_str(), static_cast<DWORD>(headers.size()),
                                  WINHTTP_ADDREQ_FLAG_ADD)) return GetLastError();
    body_ = body;
    const auto size = static_cast<DWORD>(body_.size());
    const auto sent = await(WinHttpSendRequest(handle(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            size ? body_.data() : WINHTTP_NO_REQUEST_DATA, size, size, reinterpret_cast<DWORD_PTR>(this)));
    if (sent != ERROR_SUCCESS) return sent;
    return await(WinHttpReceiveResponse(handle(), nullptr));
}

DWORD WinHttpExchange::read(DWORD& bytes, qint64 maximum)
{
    if (maximum <= 0) return ERROR_INVALID_PARAMETER;
    const auto count = static_cast<DWORD>(qMin<qint64>(maximum, buffer_.size()));
    const auto error = await(WinHttpReadData(handle(), buffer_.data(), count, nullptr));
    if (error == ERROR_SUCCESS) bytes = bytes_;
    return error;
}
}
