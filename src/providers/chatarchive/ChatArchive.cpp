// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/chatarchive/ChatArchive.hpp"

#include "Application.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "debug/AssertInGuiThread.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/chatarchive/ChatArchiveImpl.hpp"
#include "providers/twitch/IrcMessageHandler.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"
#include "util/PostToThread.hpp"
#include "util/VectorMessageSink.hpp"

#include <IrcMessage>
#include <pajlada/signals/signalholder.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QLocale>
#include <QTimer>

#include <algorithm>
#include <deque>
#include <unordered_map>

namespace {

using namespace chatterino;
using namespace chatterino::chatarchive;
using namespace std::chrono_literals;
namespace impl = chatterino::chatarchive::detail;

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
const auto &LOG = chatterinoRecentMessages;

/// The archive runs at most 8 heavy queries at once for all its clients
constexpr int MAX_ACTIVE_REQUESTS = 4;
constexpr int MAX_BUSY_RETRIES = 4;
constexpr int BACKGROUND_TIMEOUT_MS = 6000;
constexpr int INTERACTIVE_TIMEOUT_MS = 20000;
/// How long automatic loads skip the archive after it could not be reached
constexpr qint64 UNREACHABLE_PAUSE_MS = 60000;
constexpr auto CHANNEL_REFRESH_INTERVAL = 10min;
constexpr auto CHANNEL_RETRY_INTERVAL = 30s;
/// How long the URL and token must stay unchanged before they are used
constexpr auto SETTINGS_SETTLE_TIME = 800ms;
/// Time spent building messages per turn of the event loop
constexpr qint64 BUILD_SLICE_NS = 4'000'000;

QString configuredBaseUrl()
{
    return impl::normalizeBaseUrl(getSettings()->chatArchiveUrl.getValue());
}

bool configured()
{
    return getSettings()->chatArchiveEnabled &&
           !getSettings()->chatArchiveToken.getValue().trimmed().isEmpty() &&
           !configuredBaseUrl().isEmpty();
}

pajlada::Signals::NoArgSignal &channelsChangedSignal()
{
    // Not a member of the client, so widgets can listen without creating it
    static pajlada::Signals::NoArgSignal signal;
    return signal;
}

struct Job {
    QUrl url;
    Priority priority = Priority::Background;
    int attempt = 0;
    /// Runs on a worker thread. Returns what delivers the result on the GUI
    /// thread.
    std::function<std::function<void()>(const QJsonObject &)> parse;
    ErrorCallback onError;
};

class Client : public QObject
{
public:
    static Client &instance()
    {
        assertInGuiThread();
        // Owned by the application object, so it goes away with the event loop
        static auto *client = new Client(QCoreApplication::instance());
        return *client;
    }

    QString baseUrl() const
    {
        return configuredBaseUrl();
    }

    bool enabled() const
    {
        return configured();
    }

    void enqueue(Job job)
    {
        if (!this->enabled())
        {
            this->failLater(std::move(job.onError),
                            {ErrorKind::Disabled, "Chat archive is turned off"});
            return;
        }
        if (job.priority == Priority::Background && this->paused())
        {
            this->failLater(
                std::move(job.onError),
                {ErrorKind::Unreachable, "Chat archive is unreachable"});
            return;
        }

        if (job.priority == Priority::Interactive)
        {
            this->interactive_.push_back(std::move(job));
        }
        else
        {
            this->background_.push_back(std::move(job));
        }
        this->pump();
    }

    void refreshChannels()
    {
        if (!this->enabled() || this->refreshingChannels_)
        {
            return;
        }
        this->refreshingChannels_ = true;
        const auto generation = this->settingsGeneration_;
        this->enqueue({
            .url = impl::channelsUrl(this->baseUrl()),
            // Not Background, so one refresh always checks if the archive is
            // back
            .priority = Priority::Interactive,
            .parse = [this, generation](
                         const QJsonObject &root) -> std::function<void()> {
                return [this, generation,
                        channels = impl::parseChannels(root)] {
                    this->refreshingChannels_ = false;
                    if (generation != this->settingsGeneration_)
                    {
                        // Asked with an URL or token that changed since
                        this->refreshChannels();
                        return;
                    }
                    this->setChannels(channels);
                };
            },
            .onError =
                [this, generation](const Error &error) {
                    this->refreshingChannels_ = false;
                    if (generation != this->settingsGeneration_)
                    {
                        this->refreshChannels();
                        return;
                    }
                    qCDebug(LOG) << "Chat archive: loading channels failed:"
                                 << error.message;
                    this->channelsError_ = describeError(error);
                    if (!this->channelsLoaded_)
                    {
                        // Probably started before the network was up. The
                        // regular refresh is too far away to wait for.
                        this->retryTimer_.start();
                    }
                    channelsChangedSignal().invoke();
                },
        });
    }

    bool channelsPending() const
    {
        return this->enabled() && !this->channelsLoaded_ &&
               (this->refreshingChannels_ || this->settingsTimer_.isActive());
    }

    QString statusText() const
    {
        if (this->channelsLoaded_)
        {
            const auto collecting = std::ranges::count_if(
                this->channelList_, [](const auto &channel) {
                    return channel.collecting;
                });
            return QString("Connected: %1 channels in the archive, %2 being "
                           "recorded")
                .arg(localizeNumbers(this->channelList_.size()),
                     localizeNumbers(collecting));
        }
        if (!this->channelsError_.isEmpty())
        {
            auto text = this->channelsError_;
            text[0] = text[0].toUpper();
            return text;
        }
        return "Connecting...";
    }

    Coverage coverage(const QString &login)
    {
        this->ensureChannels();
        if (!this->channelsLoaded_)
        {
            return Coverage::Unknown;
        }
        // A channel the archive only knows by name has nothing to load
        auto it = this->channels_.find(login.toLower());
        return it != this->channels_.end() &&
                       (it->second.collecting ||
                        it->second.lastMessageAt.isValid())
                   ? Coverage::Archived
                   : Coverage::NotArchived;
    }

    std::optional<ArchivedChannel> channelInfo(const QString &login)
    {
        this->ensureChannels();
        auto it = this->channels_.find(login.toLower());
        if (it == this->channels_.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

private:
    explicit Client(QObject *parent)
        : QObject(parent)
    {
        this->refreshTimer_.setInterval(CHANNEL_REFRESH_INTERVAL);
        QObject::connect(&this->refreshTimer_, &QTimer::timeout, this, [this] {
            this->refreshChannels();
        });
        this->refreshTimer_.start();

        this->retryTimer_.setSingleShot(true);
        this->retryTimer_.setInterval(CHANNEL_RETRY_INTERVAL);
        QObject::connect(&this->retryTimer_, &QTimer::timeout, this, [this] {
            this->refreshChannels();
        });

        // The URL and token change with every key typed in the settings
        this->settingsTimer_.setSingleShot(true);
        this->settingsTimer_.setInterval(SETTINGS_SETTLE_TIME);
        QObject::connect(&this->settingsTimer_, &QTimer::timeout, this, [this] {
            this->ensureChannels();
        });

        // Any change to how the archive is reached invalidates what we know
        auto reset = [this] {
            this->settingsGeneration_++;
            this->pausedUntilMs_ = 0;
            this->channelsLoaded_ = false;
            this->channelsRequested_ = false;
            this->channels_.clear();
            this->channelList_.clear();
            this->channelsError_.clear();
            this->retryTimer_.stop();
            channelsChangedSignal().invoke();
            this->settingsTimer_.start();
        };
        getSettings()->chatArchiveEnabled.connect(
            [reset](const auto &) {
                reset();
            },
            this->connections_, false);
        getSettings()->chatArchiveUrl.connect(
            [reset](const auto &) {
                reset();
            },
            this->connections_, false);
        getSettings()->chatArchiveToken.connect(
            [reset](const auto &) {
                reset();
            },
            this->connections_, false);
    }

    void ensureChannels()
    {
        if (!this->channelsRequested_ && this->enabled() &&
            !this->settingsTimer_.isActive())
        {
            this->channelsRequested_ = true;
            this->refreshChannels();
        }
    }

    void setChannels(const std::vector<ArchivedChannel> &channels)
    {
        this->channels_.clear();
        this->channelList_ = channels;
        this->channelsError_.clear();
        for (const auto &channel : channels)
        {
            this->channels_.insert_or_assign(channel.login, channel);
            for (const auto &alias : channel.aliases)
            {
                this->channels_.try_emplace(alias, channel);
            }
        }
        this->channelsLoaded_ = true;
        channelsChangedSignal().invoke();
    }

    bool paused() const
    {
        return QDateTime::currentMSecsSinceEpoch() < this->pausedUntilMs_;
    }

    void failLater(ErrorCallback onError, Error error)
    {
        if (!onError)
        {
            return;
        }
        QTimer::singleShot(
            0, this, [onError = std::move(onError), error = std::move(error)] {
                onError(error);
            });
    }

    void pump()
    {
        while (this->active_ < MAX_ACTIVE_REQUESTS)
        {
            if (!this->interactive_.empty())
            {
                this->start(std::move(this->interactive_.front()));
                this->interactive_.pop_front();
            }
            else if (!this->background_.empty())
            {
                this->start(std::move(this->background_.front()));
                this->background_.pop_front();
            }
            else
            {
                return;
            }
        }
    }

    void start(Job &&job)
    {
        this->active_++;
        auto shared = std::make_shared<Job>(std::move(job));
        const auto token = getSettings()->chatArchiveToken.getValue().trimmed();

        NetworkRequest(shared->url)
            .header("Authorization", "Bearer " + token)
            .header("Accept", "application/json")
            .timeout(shared->priority == Priority::Interactive
                         ? INTERACTIVE_TIMEOUT_MS
                         : BACKGROUND_TIMEOUT_MS)
            // Parse the (possibly large) response off the GUI thread
            .concurrent()
            .onSuccess([this, shared](const NetworkResult &result) {
                auto deliver = shared->parse(result.parseJson());
                postToThread([this, deliver = std::move(deliver)] {
                    if (isAppAboutToQuit())
                    {
                        return;
                    }
                    this->active_--;
                    this->pausedUntilMs_ = 0;
                    deliver();
                    this->pump();
                });
            })
            .onError([this, shared](const NetworkResult &result) {
                auto error = impl::parseError(
                    result.status(), result.getData(), result.formatError());
                postToThread([this, shared, error = std::move(error)] {
                    if (isAppAboutToQuit())
                    {
                        return;
                    }
                    this->active_--;
                    this->failed(*shared, error);
                    this->pump();
                });
            })
            .execute();
    }

    void failed(Job &job, const Error &error)
    {
        if (error.kind == ErrorKind::Busy && job.attempt < MAX_BUSY_RETRIES)
        {
            job.attempt++;
            const auto delay = 300 * (1 << job.attempt);
            QTimer::singleShot(delay, this, [this, job = std::move(job)] {
                if (job.priority == Priority::Interactive)
                {
                    this->interactive_.push_front(job);
                }
                else
                {
                    this->background_.push_front(job);
                }
                this->pump();
            });
            return;
        }

        if (error.kind == ErrorKind::Unreachable)
        {
            this->pausedUntilMs_ =
                QDateTime::currentMSecsSinceEpoch() + UNREACHABLE_PAUSE_MS;
            // Let everything that waits fall back right away instead of
            // running into the same timeout one by one
            auto waiting = std::move(this->background_);
            this->background_.clear();
            for (auto &other : waiting)
            {
                this->failLater(std::move(other.onError), error);
            }
        }
        else
        {
            // The archive answered
            this->pausedUntilMs_ = 0;
        }

        if (job.onError)
        {
            job.onError(error);
        }
    }

    std::deque<Job> interactive_;
    std::deque<Job> background_;
    int active_ = 0;
    qint64 pausedUntilMs_ = 0;

    std::unordered_map<QString, ArchivedChannel> channels_;
    std::vector<ArchivedChannel> channelList_;
    /// Why the list of channels could not be loaded, empty if it could
    QString channelsError_;
    bool channelsLoaded_ = false;
    bool channelsRequested_ = false;
    bool refreshingChannels_ = false;
    QTimer refreshTimer_;
    /// Asks for the list again after it could not be loaded at all
    QTimer retryTimer_;
    QTimer settingsTimer_;
    /// Changes with the settings, so answers for older ones are thrown away
    uint64_t settingsGeneration_ = 0;

    pajlada::Signals::SignalHolder connections_;
};

/// Builds a page of lines in slices of a few milliseconds
class SlicedBuild : public std::enable_shared_from_this<SlicedBuild>
{
public:
    SlicedBuild(QStringList lines, std::weak_ptr<TwitchChannel> channel,
                BuildOptions options,
                std::function<void(BuiltMessages)> onDone)
        : lines_(std::move(lines))
        , channel_(std::move(channel))
        , options_(std::move(options))
        , onDone_(std::move(onDone))
        , sink_({}, MessageFlag::RecentMessage)
        , lastDate_(this->options_.dateBefore)
    {
    }

    void step()
    {
        auto channel = this->channel_.lock();
        if (!channel || isAppAboutToQuit())
        {
            return;
        }

        QElapsedTimer timer;
        timer.start();
        while (this->index_ < this->lines_.size())
        {
            this->buildLine(this->lines_[this->index_], channel.get());
            this->index_++;
            if (timer.nsecsElapsed() >= BUILD_SLICE_NS)
            {
                break;
            }
        }

        if (this->index_ < this->lines_.size())
        {
            // A short timer instead of a queued call, so input and painting
            // get their turn in between
            QTimer::singleShot(1, QCoreApplication::instance(),
                               [self = this->shared_from_this()] {
                                   self->step();
                               });
            return;
        }

        this->finish();
    }

private:
    void addDateLine(const QDate &date)
    {
        auto message = makeSystemMessage(
            QLocale().toString(date, QLocale::LongFormat), QTime(0, 0));
        this->dateLines_.insert(message.get());
        this->sink_.addMessage(message, MessageContext::Original);
    }

    void buildLine(const QString &line, TwitchChannel *channel)
    {
        auto *message = Communi::IrcMessage::fromData(
            unescapeZeroWidthJoiner(line).toUtf8(), nullptr);
        if (message == nullptr)
        {
            return;
        }

        if (auto received = message->tags().get("rm-received-ts"))
        {
            const auto date =
                QDateTime::fromMSecsSinceEpoch(received->toLongLong()).date();
            if (date.isValid())
            {
                if (this->lastDate_.isValid() && date != this->lastDate_)
                {
                    this->addDateLine(date);
                }
                this->lastDate_ = date;
                this->sawLine_ = true;
            }
        }

        IrcMessageHandler::parseMessageInto(message, this->sink_, channel);
        delete message;
    }

    void finish()
    {
        if (this->sawLine_ && this->options_.dateAfter.isValid() &&
            this->lastDate_ != this->options_.dateAfter)
        {
            this->addDateLine(this->options_.dateAfter);
        }

        BuiltMessages built;
        built.lastDate = this->sawLine_ ? this->lastDate_ : QDate();
        built.messages = std::move(this->sink_).takeMessages();
        if (this->options_.skipIDs && !this->options_.skipIDs->empty())
        {
            std::erase_if(built.messages, [this](const MessagePtr &message) {
                return !message->id.isEmpty() &&
                       this->options_.skipIDs->contains(message->id);
            });
        }
        if (std::ranges::all_of(built.messages, [this](const auto &message) {
                return this->dateLines_.contains(message.get());
            }))
        {
            // Dates of messages that are all loaded already
            built.messages.clear();
        }
        this->onDone_(std::move(built));
    }

    QStringList lines_;
    qsizetype index_ = 0;
    std::weak_ptr<TwitchChannel> channel_;
    BuildOptions options_;
    std::function<void(BuiltMessages)> onDone_;
    VectorMessageSink sink_;
    std::unordered_set<const Message *> dateLines_;
    QDate lastDate_;
    bool sawLine_ = false;
};

}  // namespace

namespace chatterino::chatarchive {

bool isEnabled()
{
    // Does not create the client: this is asked for every channel and view,
    // also when the archive is not used at all
    return configured();
}

Coverage coverage(const QString &channelLogin)
{
    if (!configured())
    {
        return Coverage::Unknown;
    }
    return Client::instance().coverage(channelLogin);
}

std::optional<ArchivedChannel> channelInfo(const QString &channelLogin)
{
    if (!configured())
    {
        return std::nullopt;
    }
    return Client::instance().channelInfo(channelLogin);
}

bool channelsPending()
{
    return configured() && Client::instance().channelsPending();
}

pajlada::Signals::NoArgSignal &channelsChanged()
{
    return channelsChangedSignal();
}

void refreshChannels()
{
    if (configured())
    {
        Client::instance().refreshChannels();
    }
}

QString statusText()
{
    if (!getSettings()->chatArchiveEnabled)
    {
        return "Turned off";
    }
    if (!configured())
    {
        return "Enter the URL and the API token of your archive";
    }
    return Client::instance().statusText();
}

void fetchIrc(const QString &channel, const IrcQuery &query, Priority priority,
              std::function<void(RawPage)> onSuccess, ErrorCallback onError)
{
    auto &client = Client::instance();
    client.enqueue({
        .url = impl::ircUrl(client.baseUrl(), channel, query),
        .priority = priority,
        .parse = [onSuccess = std::move(onSuccess)](
                     const QJsonObject &root) -> std::function<void()> {
            return [onSuccess, page = impl::parseIrcPage(root)]() mutable {
                onSuccess(std::move(page));
            };
        },
        .onError = std::move(onError),
    });
}

void fetchUserStats(const QString &channel, const QString &userID,
                    const QString &userLogin,
                    std::function<void(UserChannelStats)> onSuccess,
                    ErrorCallback onError)
{
    auto &client = Client::instance();
    client.enqueue({
        .url =
            impl::userStatsUrl(client.baseUrl(), channel, userID, userLogin),
        .priority = Priority::Interactive,
        .parse = [onSuccess = std::move(onSuccess)](
                     const QJsonObject &root) -> std::function<void()> {
            return [onSuccess, stats = impl::parseUserStats(root)]() mutable {
                onSuccess(std::move(stats));
            };
        },
        .onError = std::move(onError),
    });
}

void buildMessages(QStringList lines, std::weak_ptr<TwitchChannel> channel,
                   BuildOptions options,
                   std::function<void(BuiltMessages)> onDone)
{
    assertInGuiThread();
    std::make_shared<SlicedBuild>(std::move(lines), std::move(channel),
                                  std::move(options), std::move(onDone))
        ->step();
}

QString describeError(const Error &error)
{
    switch (error.kind)
    {
        case ErrorKind::Disabled:
            return "the chat archive is turned off";
        case ErrorKind::NotFound:
            return "the chat archive has no record of it";
        case ErrorKind::Unauthorized:
            return "the chat archive rejected the API token";
        case ErrorKind::Unreachable:
            return QString("the chat archive is unreachable (%1)")
                .arg(error.message);
        case ErrorKind::Busy:
            return "the chat archive is busy, try again in a moment";
        case ErrorKind::Other:
            break;
    }
    return QString("chat archive error: %1").arg(error.message);
}

}  // namespace chatterino::chatarchive
