// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace chatterino::emotesearch {

/// Free memory of the graphics card in MB, asked from the NVIDIA driver. With
/// more than one card it's the fullest one. Unset without an NVIDIA driver.
std::optional<qint64> freeVramMb();

/// Runs llama.cpp's llama-server with the embedding model.
///
/// The server only listens on this computer, on a random port with a random
/// password, and never goes online itself. It can't outlive Chatterino.
class LocalEmbedServer : public QObject
{
    Q_OBJECT

public:
    enum class State : std::uint8_t {
        Stopped,
        Starting,
        Ready,
    };

    explicit LocalEmbedServer(QObject *parent = nullptr);
    ~LocalEmbedServer() override;

    State state() const;

    void start(const QString &program, const QString &model);
    void stop();

    /// POST /v1/embeddings. Calls back on the GUI thread, with an unset body
    /// if the request failed.
    void embed(const QJsonObject &request,
               std::function<void(std::optional<QByteArray>)> done);

Q_SIGNALS:
    void stateChanged();
    /// The server ended by itself or never became ready
    void failed(const QString &reason);

private:
    void setState(State state);
    void fail(const QString &reason);
    void checkReady();
    QNetworkRequest request(const QString &path) const;

    State state_ = State::Stopped;
    std::unique_ptr<QProcess> process_;
    QNetworkAccessManager network_;
    /// Receives the replies. Destroyed before `network_`, so nothing calls back
    /// while this object is being destroyed.
    QObject replies_;
    QTimer readyTimer_;
    int readyChecks_ = 0;
    quint16 port_ = 0;
    QString password_;
    QByteArray lastOutput_;

    /// Windows job that ends the server together with Chatterino
    void *job_ = nullptr;
};

}  // namespace chatterino::emotesearch
