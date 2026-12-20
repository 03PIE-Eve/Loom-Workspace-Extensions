#pragma once

#include <QByteArray>
#include <QUrl>
#include <functional>
#include <memory>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

namespace plugin_runtime::github {
// One worker owns the handles and waits for each operation before issuing the next.
class WinHttpExchange final {
public:
    explicit WinHttpExchange(std::function<bool()> stop);
    ~WinHttpExchange();

    struct Timeouts {
        int setupMs;  // 解析、连接和发送各自的等待上限。
        int receiveMs;
    };
    DWORD open(const QUrl& url, const wchar_t* agent, const wchar_t* method, Timeouts timeouts);
    DWORD send(const std::wstring& headers, const QByteArray& body);
    DWORD read(DWORD& bytes, qint64 maximum);
    const char* data() const { return buffer_.constData(); }
    HINTERNET handle() const { return request_.get(); }

private:
    static void CALLBACK completed(HINTERNET, DWORD_PTR context, DWORD status, void* info, DWORD size);
    DWORD await(BOOL started);

    using InternetHandle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
    using Event = std::unique_ptr<void, decltype(&CloseHandle)>;
    std::function<bool()> stop_;
    InternetHandle session_{nullptr, WinHttpCloseHandle};
    InternetHandle connection_{nullptr, WinHttpCloseHandle};
    InternetHandle request_{nullptr, WinHttpCloseHandle};
    Event ready_{nullptr, CloseHandle};
    Event drained_{nullptr, CloseHandle};
    DWORD error_ = ERROR_SUCCESS;
    DWORD bytes_ = 0;
    QByteArray body_;
    QByteArray buffer_{64 * 1024, Qt::Uninitialized};
};
}
