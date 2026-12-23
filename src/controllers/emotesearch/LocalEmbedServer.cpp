// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/emotesearch/LocalEmbedServer.hpp"

#include "common/QLogging.hpp"

#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QLibrary>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QTcpServer>

#include <algorithm>
#include <array>

#ifdef Q_OS_WIN
#    include <Windows.h>
#endif

namespace chatterino::emotesearch {

using namespace Qt::StringLiterals;

namespace {

constexpr int READY_INTERVAL_MS = 150;
/// Loading takes 3 to 7 seconds, more from a slow disk
constexpr int MAX_READY_CHECKS = 60'000 / READY_INTERVAL_MS;
constexpr int REQUEST_TIMEOUT_MS = 30'000;

/// The few functions of NVIDIA's management library that are needed. It comes
/// with the driver, so it's loaded at runtime instead of linked.
class Nvml
{
public:
    Nvml()
    {
#ifdef Q_OS_WIN
        std::array<wchar_t, MAX_PATH> system{};
        const auto length =
            GetSystemDirectoryW(system.data(), UINT(system.size()));
        this->library_.setFileName(
            QString::fromWCharArray(system.data(), qsizetype(length)) +
            u"/nvml.dll"_s);
#else
        this->library_.setFileName(u"libnvidia-ml.so.1"_s);
#endif
        if (!this->library_.load())
        {
            return;
        }
        auto init =
            reinterpret_cast<int (*)()>(this->library_.resolve("nvmlInit_v2"));
        this->count_ = reinterpret_cast<CountFn>(
            this->library_.resolve("nvmlDeviceGetCount_v2"));
        this->handle_ = reinterpret_cast<HandleFn>(
            this->library_.resolve("nvmlDeviceGetHandleByIndex_v2"));
        this->memory_ = reinterpret_cast<MemoryFn>(
            this->library_.resolve("nvmlDeviceGetMemoryInfo"));
        this->ready_ = init && this->count_ && this->handle_ && this->memory_ &&
                       init() == 0;
    }

    std::optional<qint64> freeMb() const
    {
        unsigned count = 0;
        if (!this->ready_ || this->count_(&count) != 0)
        {
            return std::nullopt;
        }
        std::optional<qint64> out;
        for (unsigned i = 0; i < count; i++)
        {
            void *device = nullptr;
            Memory memory{};
            if (this->handle_(i, &device) != 0 ||
                this->memory_(device, &memory) != 0)
            {
                continue;
            }
            const auto mb = qint64(memory.free / (1024 * 1024));
            out = out ? std::min(*out, mb) : mb;
        }
        return out;
    }

private:
    struct Memory {
        unsigned long long total;
        unsigned long long free;
        unsigned long long used;
    };
    using CountFn = int (*)(unsigned *);
    using HandleFn = int (*)(unsigned, void **);
    using MemoryFn = int (*)(void *, Memory *);

    QLibrary library_;
    CountFn count_ = nullptr;
    HandleFn handle_ = nullptr;
    MemoryFn memory_ = nullptr;
    bool ready_ = false;
};

quint16 findFreePort()
{
    QTcpServer server;
    if (!server.listen(QHostAddress::LocalHost, 0))
    {
        return 0;
    }
    return server.serverPort();
}

QString randomPassword()
{
    std::array<quint32, 8> values{};
    QRandomGenerator::system()->fillRange(values.data(),
                                          qsizetype(values.size()));
    return QString::fromLatin1(
        QByteArray(reinterpret_cast<const char *>(values.data()),
                   qsizetype(sizeof(values)))
            .toHex());
}

}  // namespace

std::optional<qint64> freeVramMb()
{
    static const Nvml nvml;
    return nvml.freeMb();
}

LocalEmbedServer::LocalEmbedServer(QObject *parent)
    : QObject(parent)
{
    // The server is on this computer, a proxy can't reach it
    this->network_.setProxy(QNetworkProxy::NoProxy);

    this->readyTimer_.setInterval(READY_INTERVAL_MS);
    QObject::connect(&this->readyTimer_, &QTimer::timeout, this,
                     &LocalEmbedServer::checkReady);

#ifdef Q_OS_WIN
    this->job_ = CreateJobObjectW(nullptr, nullptr);
    if (this->job_)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(this->job_, JobObjectExtendedLimitInformation,
                                &info, sizeof(info));
    }
#endif
}

LocalEmbedServer::~LocalEmbedServer()
{
    this->blockSignals(true);
    this->stop();
#ifdef Q_OS_WIN
    if (this->job_)
    {
        CloseHandle(this->job_);
    }
#endif
}

LocalEmbedServer::State LocalEmbedServer::state() const
{
    return this->state_;
}

void LocalEmbedServer::start(const QString &program, const QString &model)
{
    if (this->state_ != State::Stopped)
    {
        return;
    }

    this->port_ = findFreePort();
    this->password_ = randomPassword();
    this->lastOutput_.clear();
    this->readyChecks_ = 0;

    this->process_ = std::make_unique<QProcess>();
    auto *process = this->process_.get();
    process->setProgram(program);
    process->setWorkingDirectory(QFileInfo(program).absolutePath());
    process->setArguments({
        u"-m"_s,
        model,
        u"--embeddings"_s,
        // Never download anything
        u"--offline"_s,
        u"--host"_s,
        u"127.0.0.1"_s,
        u"--port"_s,
        QString::number(this->port_),
        u"-c"_s,
        u"8192"_s,
        u"-b"_s,
        u"2048"_s,
        u"-ub"_s,
        u"2048"_s,
        u"-np"_s,
        u"16"_s,
        u"-kvu"_s,
        u"--no-webui"_s,
        u"-ngl"_s,
        u"99"_s,
    });

    // llama.cpp reads options from LLAMA_ARG_*, don't let any slip in. The
    // password goes this way because command lines can be read by others.
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto &name : environment.keys())
    {
        if (name.startsWith(u"LLAMA_"_s, Qt::CaseInsensitive) ||
            name.startsWith(u"HF_"_s, Qt::CaseInsensitive))
        {
            environment.remove(name);
        }
    }
    environment.insert(u"LLAMA_API_KEY"_s, this->password_);
    process->setProcessEnvironment(environment);
    process->setProcessChannelMode(QProcess::MergedChannels);

    QObject::connect(process, &QProcess::readyRead, this, [this, process] {
        this->lastOutput_ =
            (this->lastOutput_ + process->readAll()).right(2000);
    });
    QObject::connect(process, &QProcess::started, this, [this, process] {
#ifdef Q_OS_WIN
        if (this->job_)
        {
            auto *handle = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE,
                                       FALSE, DWORD(process->processId()));
            if (handle)
            {
                AssignProcessToJobObject(this->job_, handle);
                CloseHandle(handle);
            }
        }
#endif
        this->readyTimer_.start();
    });
    QObject::connect(process, &QProcess::errorOccurred, this,
                     [this, process](QProcess::ProcessError error) {
                         if (error == QProcess::FailedToStart)
                         {
                             this->fail(process->errorString());
                         }
                     });
    QObject::connect(process, &QProcess::finished, this, [this](int code) {
        this->fail(u"it ended with code "_s + QString::number(code));
    });

    qCDebug(chatterinoEmoteSearch) << "Starting the local model";
    this->setState(State::Starting);
    process->start();
}

void LocalEmbedServer::stop()
{
    this->readyTimer_.stop();
    if (auto process = std::move(this->process_))
    {
        process->disconnect(this);
        if (process->state() != QProcess::NotRunning)
        {
            qCDebug(chatterinoEmoteSearch) << "Stopping the local model";
            // It has nothing to save and no window that could be asked nicely
            process->kill();
            process->waitForFinished(2000);
        }
        // This can run inside one of the process' own signals
        process.release()->deleteLater();
    }
    this->setState(State::Stopped);
}

void LocalEmbedServer::fail(const QString &reason)
{
    qCWarning(chatterinoEmoteSearch).noquote()
        << "The local model stopped:" << reason << "\n"
        << QString::fromUtf8(this->lastOutput_);
    // First, so that nobody tries to start it again when the state changes
    this->failed(reason);
    this->stop();
}

void LocalEmbedServer::checkReady()
{
    if (++this->readyChecks_ > MAX_READY_CHECKS)
    {
        this->fail(u"it took too long to load"_s);
        return;
    }

    auto *reply = this->network_.get(this->request(u"/health"_s));
    QObject::connect(
        reply, &QNetworkReply::finished, &this->replies_,
        [this, reply, port = this->port_] {
            reply->deleteLater();
            if (reply->error() == QNetworkReply::NoError &&
                this->state_ == State::Starting && this->port_ == port)
            {
                this->readyTimer_.stop();
                qCDebug(chatterinoEmoteSearch) << "The local model is ready";
                this->setState(State::Ready);
            }
        });
}

QNetworkRequest LocalEmbedServer::request(const QString &path) const
{
    QUrl url;
    url.setScheme(u"http"_s);
    url.setHost(u"127.0.0.1"_s);
    url.setPort(this->port_);
    url.setPath(path);
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization",
                         "Bearer " + this->password_.toLatin1());
    request.setTransferTimeout(REQUEST_TIMEOUT_MS);
    return request;
}

void LocalEmbedServer::embed(
    const QJsonObject &request,
    std::function<void(std::optional<QByteArray>)> done)
{
    auto *reply = this->network_.post(
        this->request(u"/v1/embeddings"_s),
        QJsonDocument(request).toJson(QJsonDocument::Compact));
    QObject::connect(reply, &QNetworkReply::finished, &this->replies_,
                     [reply, done = std::move(done)] {
                         reply->deleteLater();
                         if (reply->error() != QNetworkReply::NoError)
                         {
                             qCWarning(chatterinoEmoteSearch)
                                 << "Local embedding failed:"
                                 << reply->errorString();
                             done(std::nullopt);
                             return;
                         }
                         done(reply->readAll());
                     });
}

void LocalEmbedServer::setState(State state)
{
    if (this->state_ != state)
    {
        this->state_ = state;
        this->stateChanged();
    }
}

}  // namespace chatterino::emotesearch
