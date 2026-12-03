#pragma once

#include <winsock2.h>

#include <QByteArray>
#include <QDeadlineTimer>
#include <QUrl>
#include <stdexcept>

// One HTTP connection controlled by the test thread. The client runs on its own worker.
class LoopbackHttpServer final {
public:
    LoopbackHttpServer()
    {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
            throw std::runtime_error("could not initialize the loopback server");

        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int size = sizeof(address);
        if (listener_ == INVALID_SOCKET ||
            bind(listener_, reinterpret_cast<sockaddr*>(&address), size) == SOCKET_ERROR ||
            listen(listener_, 1) == SOCKET_ERROR ||
            getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) == SOCKET_ERROR) {
            close();
            throw std::runtime_error("could not listen on a loopback port");
        }
        port_ = ntohs(address.sin_port);
    }

    LoopbackHttpServer(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;
    ~LoopbackHttpServer() { close(); }

    QUrl url(const QString& path) const
    {
        QUrl url;
        url.setScheme(QStringLiteral("http"));
        url.setHost(QStringLiteral("127.0.0.1"));
        url.setPort(port_);
        url.setPath(path);
        return url;
    }

    QByteArray receiveRequest(int bodySize = 0)
    {
        const QDeadlineTimer deadline(5000);
        waitReadable(listener_, deadline);
        client_ = accept(listener_, nullptr, nullptr);
        if (client_ == INVALID_SOCKET)
            throw std::runtime_error("could not accept the loopback request");

        QByteArray request;
        for (;;) {
            waitReadable(client_, deadline);
            char buffer[1024];
            const int received = recv(client_, buffer, sizeof(buffer), 0);
            if (received <= 0) throw std::runtime_error("incomplete loopback request");
            request.append(buffer, received);
            const int separator = request.indexOf("\r\n\r\n");
            if (separator >= 0 && request.size() >= separator + 4 + bodySize) return request;
        }
    }

    void send(const QByteArray& bytes)
    {
        int sent = 0;
        while (sent < bytes.size()) {
            const int count = ::send(client_, bytes.constData() + sent, bytes.size() - sent, 0);
            if (count <= 0) throw std::runtime_error("could not write the loopback response");
            sent += count;
        }
    }

private:
    static void waitReadable(SOCKET socket, const QDeadlineTimer& deadline)
    {
        fd_set sockets;
        FD_ZERO(&sockets);
        FD_SET(socket, &sockets);
        const auto ms = deadline.remainingTime();
        timeval timeout{static_cast<long>(ms / 1000), static_cast<long>((ms % 1000) * 1000)};
        if (select(0, &sockets, nullptr, nullptr, &timeout) != 1)
            throw std::runtime_error("timed out waiting for the loopback client");
    }

    void close()
    {
        if (client_ != INVALID_SOCKET) closesocket(client_);
        if (listener_ != INVALID_SOCKET) closesocket(listener_);
        WSACleanup();
    }

    SOCKET listener_ = INVALID_SOCKET;
    SOCKET client_ = INVALID_SOCKET;
    quint16 port_ = 0;
};
