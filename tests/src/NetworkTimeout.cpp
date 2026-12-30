// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "NetworkHelpers.hpp"
#include "Test.hpp"

#include <QElapsedTimer>
#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <chrono>
#include <optional>

using namespace chatterino;
using namespace std::chrono_literals;

namespace {

/// Accepts connections. HTTP requests get a response after `responseDelay`, or
/// never if there's none. TLS handshakes are never answered.
class LocalServer
{
public:
    explicit LocalServer(
        std::optional<std::chrono::milliseconds> responseDelay = {})
    {
        QObject::connect(
            &this->server_, &QTcpServer::newConnection, [this, responseDelay] {
                while (auto *socket = this->server_.nextPendingConnection())
                {
                    this->connections++;
                    QObject::connect(
                        socket, &QTcpSocket::readyRead, socket,
                        [this, socket, responseDelay] {
                            this->received += socket->readAll();
                            if (!responseDelay)
                            {
                                return;
                            }
                            QTimer::singleShot(*responseDelay, socket, [socket] {
                                socket->write("HTTP/1.1 200 OK\r\n"
                                              "Content-Length: 2\r\n\r\nok");
                            });
                        });
                }
            });
        this->server_.listen(QHostAddress::LocalHost);
    }

    QUrl url(const QString &scheme) const
    {
        return {QString("%1://127.0.0.1:%2/")
                    .arg(scheme)
                    .arg(this->server_.serverPort())};
    }

    int connections = 0;
    QByteArray received;

private:
    QTcpServer server_;
};

struct Outcome {
    /// The callbacks in the order they were called
    QStringList callbacks;
    std::optional<NetworkResult::NetworkError> error;
    std::chrono::milliseconds elapsed{};

    RequestWaiter waiter;
    QElapsedTimer timer;

    void start(NetworkRequest &&request)
    {
        this->timer.start();
        std::move(request)
            .onSuccess([this](const NetworkResult & /*result*/) {
                this->callbacks.append("success");
            })
            .onError([this](const NetworkResult &result) {
                this->callbacks.append("error");
                this->error = result.error();
            })
            .finally([this] {
                this->callbacks.append("finally");
                this->elapsed =
                    std::chrono::milliseconds(this->timer.elapsed());
                this->waiter.requestDone();
            })
            .execute();
    }
};

const QStringList FAILED{"error", "finally"};
const QStringList SUCCEEDED{"success", "finally"};

}  // namespace

TEST(NetworkTimeout, StuckInTlsHandshake)
{
    LocalServer server;
    Outcome outcome;
    outcome.start(
        NetworkRequest(server.url("https")).timeout(200).sendTimeout(800));
    outcome.waiter.waitForRequest();

    EXPECT_EQ(outcome.callbacks, FAILED);
    EXPECT_EQ(outcome.error, NetworkResult::NetworkError::TimeoutError);
    EXPECT_GE(server.connections, 1);
    // The normal timeout must not apply before the request is sent
    EXPECT_GE(outcome.elapsed, 700ms);
}

TEST(NetworkTimeout, SentWithoutResponse)
{
    LocalServer server;
    Outcome outcome;
    outcome.start(
        NetworkRequest(server.url("http")).timeout(500).sendTimeout(20'000));
    outcome.waiter.waitForRequest();

    EXPECT_EQ(outcome.callbacks, FAILED);
    EXPECT_EQ(outcome.error, NetworkResult::NetworkError::TimeoutError);
    EXPECT_TRUE(server.received.startsWith("GET / "));
    EXPECT_GE(outcome.elapsed, 400ms);
    EXPECT_LT(outcome.elapsed, 10s);
}

/// A request that times out must not affect other requests
TEST(NetworkTimeout, OtherRequestsContinue)
{
    LocalServer stuckServer;
    LocalServer slowServer(1500ms);

    Outcome slow;
    slow.start(NetworkRequest(slowServer.url("http")).timeout(5000));
    Outcome stuck;
    stuck.start(
        NetworkRequest(stuckServer.url("https")).timeout(200).sendTimeout(500));

    stuck.waiter.waitForRequest();
    EXPECT_EQ(stuck.callbacks, FAILED);
    EXPECT_TRUE(slowServer.received.startsWith("GET / "));
    EXPECT_TRUE(slow.callbacks.isEmpty());

    // New requests work while the slow one is still running
    LocalServer fastServer(0ms);
    Outcome fast;
    fast.start(NetworkRequest(fastServer.url("http")).timeout(5000));
    fast.waiter.waitForRequest();
    EXPECT_EQ(fast.callbacks, SUCCEEDED);

    slow.waiter.waitForRequest();
    EXPECT_EQ(slow.callbacks, SUCCEEDED);
}

/// After a timeout, requests to the same host must use a new connection
TEST(NetworkTimeout, NewConnectionAfterTimeout)
{
    LocalServer server;

    Outcome first;
    first.start(
        NetworkRequest(server.url("https")).timeout(200).sendTimeout(500));
    first.waiter.waitForRequest();
    const auto connections = server.connections;

    Outcome second;
    second.start(
        NetworkRequest(server.url("https")).timeout(200).sendTimeout(500));
    second.waiter.waitForRequest();

    EXPECT_EQ(second.callbacks, FAILED);
    EXPECT_GT(server.connections, connections);
}
