// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/youtube/YouTubeChannel.hpp"

#include "Application.hpp"
#include "common/Literals.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "messages/Emote.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "util/FormatTime.hpp"
#include "util/QStringHash.hpp"

#include <QStringBuilder>
#include <QUrlQuery>

#include <algorithm>
#include <utility>

namespace {

using namespace chatterino;
using namespace chatterino::youtube;
using namespace literals;
using namespace std::chrono_literals;

/// Used until we know which version YouTube currently uses
const QString DEFAULT_CLIENT_VERSION = u"2.20261201.00.00"_s;

/// The chat page is only served to browsers. Nothing else needs this.
constexpr const char *BROWSER_USER_AGENT =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36";

constexpr int REQUEST_TIMEOUT_MS = 20'000;

/// How often to ask for new messages. YouTube tells its own page about new
/// messages through another connection, so the interval in its responses (10s)
/// would be too slow.
constexpr auto MIN_POLL_INTERVAL = 1500ms;
constexpr auto MAX_POLL_INTERVAL = 3000ms;
constexpr auto RATE_LIMIT_DELAY = 30s;
constexpr auto MAX_RETRY_DELAY = 1min;
/// Reconnect after this many failed requests in a row
constexpr unsigned MAX_POLL_FAILURES = 4;

/// How often to check if the next stream started
constexpr auto OFFLINE_INTERVAL = 60s;
/// How often to check for a new title and whether the stream is still live
constexpr auto REFRESH_INTERVAL = 60s;

constexpr auto RELEASE_INTERVAL = 50ms;

constexpr size_t MAX_AUTHORS = 20'000;

std::unordered_map<QString, std::weak_ptr<YouTubeChannel>> &openChannels()
{
    static std::unordered_map<QString, std::weak_ptr<YouTubeChannel>> channels;
    return channels;
}

std::string emoteSettingPath(const QString &channelName)
{
    return "/youtube/twitchEmotes/" + channelName.toStdString();
}

NetworkRequest makeRequest(const QString &endpoint, QJsonObject body,
                           const QString &clientVersion)
{
    body["context"_L1] = QJsonObject{
        {"client"_L1, QJsonObject{{"clientName"_L1, "WEB"_L1},
                                  {"clientVersion"_L1, clientVersion},
                                  {"hl"_L1, "en"_L1}}}};
    return NetworkRequest(QUrl(u"https://www.youtube.com/youtubei/v1/" %
                               endpoint % u"?prettyPrint=false"),
                          NetworkRequestType::Post)
        .json(body)
        .timeout(REQUEST_TIMEOUT_MS)
        .sendTimeout(REQUEST_TIMEOUT_MS);
}

std::chrono::milliseconds retryDelay(unsigned failures)
{
    return std::min<std::chrono::milliseconds>(
        2s * (1U << std::min(failures, 10U)), MAX_RETRY_DELAY);
}

}  // namespace

namespace chatterino {

std::shared_ptr<YouTubeChannel> YouTubeChannel::getOrCreate(
    const YouTubeSource &source)
{
    if (auto channel = YouTubeChannel::find(source.channelName()))
    {
        return channel;
    }

    std::erase_if(openChannels(), [](const auto &it) {
        return it.second.expired();
    });
    auto channel = std::make_shared<YouTubeChannel>(source);
    openChannels()[channel->getName()] = channel;

    channel->twitchEmoteChannel_ = pajlada::Settings::Setting<QString>::get(
        emoteSettingPath(channel->getName()));
    channel->loadTwitchEmotes();
    channel->connect();
    return channel;
}

std::shared_ptr<YouTubeChannel> YouTubeChannel::find(const QString &channelName)
{
    const auto it = openChannels().find(channelName);
    return it == openChannels().end() ? nullptr : it->second.lock();
}

std::vector<std::shared_ptr<YouTubeChannel>> YouTubeChannel::all()
{
    std::vector<std::shared_ptr<YouTubeChannel>> channels;
    for (const auto &[name, weak] : openChannels())
    {
        if (auto channel = weak.lock())
        {
            channels.push_back(std::move(channel));
        }
    }
    return channels;
}

YouTubeChannel::YouTubeChannel(YouTubeSource source)
    : Channel(source.channelName(), Channel::Type::YouTube)
    , source_(std::move(source))
    , displayName_(this->getName())
    , clientVersion_(DEFAULT_CLIENT_VERSION)
{
    this->platform_ = u"youtube"_s;

    this->nextStepTimer_.setSingleShot(true);
    QObject::connect(&this->nextStepTimer_, &QTimer::timeout, [this] {
        if (this->nextStepIsPoll_)
        {
            this->poll();
        }
        else
        {
            this->connect();
        }
    });

    this->refreshTimer_.setInterval(REFRESH_INTERVAL);
    QObject::connect(&this->refreshTimer_, &QTimer::timeout, [this] {
        this->refreshVideo();
    });

    this->releaseTimer_.setInterval(RELEASE_INTERVAL);
    QObject::connect(&this->releaseTimer_, &QTimer::timeout, [this] {
        this->releaseQueued();
    });
}

const QString &YouTubeChannel::getDisplayName() const
{
    return this->displayName_;
}

const QString &YouTubeChannel::getLocalizedName() const
{
    return this->displayName_;
}

bool YouTubeChannel::canSendMessage() const
{
    return false;
}

bool YouTubeChannel::isWritable() const
{
    return false;
}

void YouTubeChannel::sendMessage(const QString &message)
{
    // The input is read-only, but custom commands can end up here
    if (!message.isEmpty())
    {
        this->addSystemMessage(
            u"Sending messages to YouTube isn't supported yet."_s);
    }
}

bool YouTubeChannel::isLive() const
{
    return this->status_ == Status::Live;
}

bool YouTubeChannel::canReconnect() const
{
    return true;
}

void YouTubeChannel::reconnect()
{
    this->failures_ = 0;
    this->lastNotice_.clear();
    this->connect();
}

QString YouTubeChannel::getCurrentStreamID() const
{
    return this->video_.videoID;
}

const YouTubeSource &YouTubeChannel::source() const
{
    return this->source_;
}

YouTubeChannel::Status YouTubeChannel::status() const
{
    return this->status_;
}

const VideoInfo &YouTubeChannel::video() const
{
    return this->video_;
}

QUrl YouTubeChannel::url() const
{
    if (!this->video_.videoID.isEmpty())
    {
        return YouTubeSource{
            .kind = YouTubeSource::Kind::Video,
            .value = this->video_.videoID,
        }
            .url();
    }
    return this->source_.url();
}

QUrl YouTubeChannel::chatUrl() const
{
    if (this->video_.videoID.isEmpty())
    {
        return {};
    }
    return QUrl(u"https://www.youtube.com/live_chat?is_popout=1&v=" %
                this->video_.videoID);
}

QString YouTubeChannel::titleSuffix() const
{
    if (this->status_ != Status::Live && this->status_ != Status::Upcoming)
    {
        return {};
    }
    QString suffix =
        this->status_ == Status::Live ? u" (live)"_s : u" (upcoming)"_s;
    if (getSettings()->headerStreamTitle && !this->video_.title.isEmpty())
    {
        suffix += u" - " % this->video_.title;
    }
    return suffix;
}

QString YouTubeChannel::tooltip() const
{
    QString text = u"<p style=\"text-align: center;\">" %
                   this->displayName_.toHtmlEscaped() % u"<br>";
    if (this->status_ != Status::Live && this->status_ != Status::Upcoming)
    {
        return text % u"Offline</p>";
    }

    text += this->video_.title.toHtmlEscaped() % u"<br>";
    if (this->status_ == Status::Upcoming)
    {
        text += u"Upcoming on YouTube"_s;
    }
    else
    {
        text += u"Live on YouTube"_s;
        if (this->video_.startedAt.isValid())
        {
            text += u" for " %
                    formatTime(static_cast<int>(this->video_.startedAt.secsTo(
                        QDateTime::currentDateTimeUtc())));
        }
    }
    return text % u"</p>";
}

std::optional<Author> YouTubeChannel::findAuthor(const QString &login) const
{
    const auto it = this->authors_.find(login.toLower());
    if (it == this->authors_.end())
    {
        return std::nullopt;
    }
    return it->second;
}

template <typename F>
auto YouTubeChannel::guarded(F callback)
{
    return [weak = this->weak_from_this(), generation = this->generation_,
            callback = std::move(callback)](const auto &...args) {
        auto shared = weak.lock();
        if (!shared)
        {
            return;
        }
        auto *self = static_cast<YouTubeChannel *>(shared.get());
        if (self->generation_ != generation)
        {
            return;
        }
        callback(*self, args...);
    };
}

void YouTubeChannel::connect()
{
    this->generation_++;
    this->nextStepTimer_.stop();
    this->refreshTimer_.stop();
    this->continuation_.clear();
    this->receivedHistory_ = false;
    this->notLiveCount_ = 0;

    // Don't lose messages that weren't shown yet
    this->queueDeadline_ = {};
    this->releaseQueued();

    if (this->source_.kind == YouTubeSource::Kind::Video)
    {
        this->loadVideo(this->source_.value);
    }
    else
    {
        this->findStream();
    }
}

void YouTubeChannel::findStream()
{
    makeRequest(u"navigation/resolve_url"_s,
                {{"url"_L1, this->source_.url().toString() + "/live"}},
                this->clientVersion_)
        .onSuccess(this->guarded([](auto &self, const NetworkResult &result) {
            const auto resolved = parseResolvedUrl(result.parseJson());
            if (!resolved.videoID.isEmpty())
            {
                self.loadVideo(resolved.videoID);
                return;
            }
            self.failures_ = 0;
            self.retryConnect(self.displayName_ %
                                  u" is offline. Chat will show up here when a "
                                  "stream starts.",
                              OFFLINE_INTERVAL);
        }))
        .onError(this->guarded([](auto &self, const NetworkResult &result) {
            if (result.status() == 404)
            {
                self.video_ = {};
                self.setStatus(Status::Offline);
                self.notice(u"There's no YouTube channel at " %
                            self.source_.url().toString() % u'.');
                return;
            }
            self.failures_++;
            self.retryConnect(u"Couldn't reach YouTube (" %
                                  result.formatError() % u"). Retrying...",
                              retryDelay(self.failures_));
        }))
        .execute();
}

void YouTubeChannel::loadVideo(const QString &videoID)
{
    makeRequest(u"player"_s, {{"videoId"_L1, videoID}}, this->clientVersion_)
        .onSuccess(this->guarded([](auto &self, const NetworkResult &result) {
            const auto video = parseVideoInfo(result.parseJson());
            if (video && (video->isLive || video->isUpcoming))
            {
                self.video_ = *video;
                if (!video->channelName.isEmpty())
                {
                    self.displayName_ = video->channelName;
                }
                self.loadChatPage();
                return;
            }

            if (self.source_.kind != YouTubeSource::Kind::Video)
            {
                // It ended just now
                self.retryConnect(self.displayName_ %
                                      u" is offline. Chat will show up here "
                                      "when a stream starts.",
                                  OFFLINE_INTERVAL);
                return;
            }
            // This is about one video, and streams don't come back
            if (video && !video->channelName.isEmpty())
            {
                self.displayName_ = video->channelName;
            }
            self.video_ = {};
            self.setStatus(Status::Offline);
            self.notice(video ? u"This video isn't live."_s
                              : u"This video doesn't exist or is private."_s);
        }))
        .onError(this->guarded([](auto &self, const NetworkResult &result) {
            self.failures_++;
            self.retryConnect(u"Couldn't reach YouTube (" %
                                  result.formatError() % u"). Retrying...",
                              retryDelay(self.failures_));
        }))
        .execute();
}

void YouTubeChannel::loadChatPage()
{
    auto url = this->chatUrl();
    QUrlQuery query(url);
    query.addQueryItem("hl", "en");
    url.setQuery(query);

    NetworkRequest(url)
        .header("User-Agent", BROWSER_USER_AGENT)
        .header("Accept-Language", "en")
        .timeout(REQUEST_TIMEOUT_MS)
        .sendTimeout(REQUEST_TIMEOUT_MS)
        .onSuccess(this->guarded([](auto &self, const NetworkResult &result) {
            const auto page = parseChatPage(result.getData());
            if (!page.clientVersion.isEmpty())
            {
                self.clientVersion_ = page.clientVersion;
            }
            if (page.continuation.isEmpty())
            {
                const auto reason = page.unavailableReason.isEmpty()
                                        ? u"This stream has no live chat."_s
                                        : page.unavailableReason;
                self.retryConnect(reason, OFFLINE_INTERVAL);
                return;
            }
            self.continuation_ = page.continuation;
            self.poll();
        }))
        .onError(this->guarded([](auto &self, const NetworkResult &result) {
            self.failures_++;
            self.retryConnect(u"Couldn't load YouTube's chat (" %
                                  result.formatError() % u"). Retrying...",
                              retryDelay(self.failures_));
        }))
        .execute();
}

void YouTubeChannel::poll()
{
    makeRequest(u"live_chat/get_live_chat"_s,
                {{"continuation"_L1, this->continuation_}},
                this->clientVersion_)
        .onSuccess(this->guarded([](auto &self, const NetworkResult &result) {
            self.handleUpdate(parseChatUpdate(result.parseJson()));
        }))
        .onError(this->guarded([](auto &self, const NetworkResult &result) {
            self.pollFailed(result.formatError(), result.status());
        }))
        .execute();
}

void YouTubeChannel::handleUpdate(const ChatUpdate &update)
{
    this->failures_ = 0;

    if (!this->receivedHistory_)
    {
        this->receivedHistory_ = true;
        this->pollInterval_ = MIN_POLL_INTERVAL;
        this->handleEvents(update.events, true);
        this->connected();
    }
    else if (!update.events.empty())
    {
        this->pollInterval_ = MIN_POLL_INTERVAL;
        this->enqueue(update.events);
    }
    else
    {
        this->pollInterval_ = std::min<std::chrono::milliseconds>(
            this->pollInterval_ * 3 / 2, MAX_POLL_INTERVAL);
    }

    if (update.continuation.isEmpty())
    {
        this->streamEnded();
        return;
    }
    this->continuation_ = update.continuation;
    this->nextStepIsPoll_ = true;
    this->nextStepTimer_.start(this->pollInterval_);
}

void YouTubeChannel::pollFailed(const QString &error,
                                std::optional<int> httpStatus)
{
    this->failures_++;
    qCDebug(chatterinoYouTube) << "Polling failed" << this->getName() << error
                               << "failures:" << this->failures_;

    // The continuation can expire, e.g. while the computer sleeps
    const bool isInvalid = httpStatus == 400 || httpStatus == 404;
    if (isInvalid || this->failures_ >= MAX_POLL_FAILURES)
    {
        this->retryConnect(u"Lost the connection to YouTube's chat (" % error %
                               u"). Reconnecting...",
                           retryDelay(this->failures_));
        return;
    }

    auto delay = retryDelay(this->failures_);
    if (httpStatus == 429 || httpStatus == 403)
    {
        delay = std::max<std::chrono::milliseconds>(delay, RATE_LIMIT_DELAY);
    }
    this->nextStepIsPoll_ = true;
    this->nextStepTimer_.start(delay);
}

void YouTubeChannel::retryConnect(const QString &reason,
                                  std::chrono::milliseconds delay)
{
    this->generation_++;
    this->refreshTimer_.stop();
    this->video_ = {};
    this->setStatus(Status::Offline);
    this->notice(reason);
    this->nextStepIsPoll_ = false;
    this->nextStepTimer_.start(delay);
}

void YouTubeChannel::connected()
{
    this->refreshTimer_.start();
    this->setStatus(this->video_.isUpcoming ? Status::Upcoming : Status::Live);
    this->notice(u"Connected to " % this->displayName_ % u": " %
                 this->video_.title);
}

void YouTubeChannel::streamEnded()
{
    this->notice(u"The stream has ended."_s);
    this->video_ = {};

    if (this->source_.kind == YouTubeSource::Kind::Video)
    {
        this->generation_++;
        this->nextStepTimer_.stop();
        this->refreshTimer_.stop();
        this->setStatus(Status::Offline);
        return;
    }
    this->retryConnect(this->displayName_ %
                           u" is offline. Chat will show up here when a stream "
                           "starts.",
                       OFFLINE_INTERVAL);
}

void YouTubeChannel::refreshVideo()
{
    makeRequest(u"player"_s, {{"videoId"_L1, this->video_.videoID}},
                this->clientVersion_)
        .onSuccess(this->guarded([](auto &self, const NetworkResult &result) {
            const auto video = parseVideoInfo(result.parseJson());
            if (!video)
            {
                // Not worth disconnecting, the chat works
                return;
            }
            if (!video->isLive && !video->isUpcoming)
            {
                // The chat of an ended stream can stay open for a while
                self.notLiveCount_++;
                if (self.notLiveCount_ >= 2)
                {
                    self.streamEnded();
                }
                return;
            }
            self.notLiveCount_ = 0;

            const bool changed = self.video_.title != video->title;
            self.video_ = *video;
            const auto status =
                video->isUpcoming ? Status::Upcoming : Status::Live;
            if (self.status_ != status)
            {
                self.setStatus(status);
            }
            else if (changed)
            {
                self.statusChanged.invoke();
            }
        }))
        .execute();
}

void YouTubeChannel::enqueue(std::vector<ChatEvent> events)
{
    // Anything that's still waiting was late already
    this->queueDeadline_ = {};
    this->releaseQueued();

    this->queue_.insert(this->queue_.end(),
                        std::make_move_iterator(events.begin()),
                        std::make_move_iterator(events.end()));
    this->queueDeadline_ =
        QDateTime::currentDateTimeUtc().addDuration(this->pollInterval_);
    this->releaseTimer_.start();
    this->releaseQueued();
}

void YouTubeChannel::releaseQueued()
{
    size_t count = this->queue_.size();
    if (this->queueDeadline_.isValid())
    {
        const auto remaining = std::max<qint64>(
            QDateTime::currentDateTimeUtc().msecsTo(this->queueDeadline_), 1);
        const auto ticks =
            static_cast<size_t>((remaining + RELEASE_INTERVAL.count() - 1) /
                                RELEASE_INTERVAL.count());
        // Rounded up, so the queue is always empty at the deadline
        count = (count + ticks - 1) / ticks;
    }

    // Handling an event can run anything that's connected to our signals
    const auto lifetime = this->shared_from_this();
    std::vector<ChatEvent> events(
        std::make_move_iterator(this->queue_.begin()),
        std::make_move_iterator(this->queue_.begin() +
                                static_cast<std::ptrdiff_t>(count)));
    this->queue_.erase(
        this->queue_.begin(),
        this->queue_.begin() + static_cast<std::ptrdiff_t>(count));
    if (this->queue_.empty())
    {
        this->releaseTimer_.stop();
    }
    this->handleEvents(events, false);
}

void YouTubeChannel::handleEvents(const std::vector<ChatEvent> &events,
                                  bool isHistory)
{
    if (events.empty())
    {
        return;
    }

    if (isHistory)
    {
        std::vector<MessagePtr> messages;
        for (const auto &event : events)
        {
            if (event.kind != ChatEvent::Kind::Add &&
                event.kind != ChatEvent::Kind::Replace)
            {
                continue;
            }
            this->rememberAuthor(event.item.author);
            auto message =
                makeChatMessage(event.item, this, this->emotes_).first;
            if (message)
            {
                message->flags.set(MessageFlag::RecentMessage);
                messages.push_back(std::move(message));
            }
        }
        // This skips messages we already have from before a reconnect
        this->fillInMissingMessages(messages);
    }

    bool deleted = false;
    for (const auto &event : events)
    {
        const bool isDeletion = event.kind == ChatEvent::Kind::DeleteMessage ||
                                event.kind == ChatEvent::Kind::DeleteAuthor;
        if (isHistory && !isDeletion)
        {
            continue;
        }
        this->handleEvent(event);
        deleted |= isDeletion;
    }

    if (deleted)
    {
        getApp()->getWindows()->forceLayoutChannelViews();
    }
}

void YouTubeChannel::handleEvent(const ChatEvent &event)
{
    switch (event.kind)
    {
        case ChatEvent::Kind::Add:
            this->addChatItem(event.item);
            break;
        case ChatEvent::Kind::Replace:
            this->replaceChatItem(event.targetID, event.item);
            break;
        case ChatEvent::Kind::DeleteMessage:
            this->disableMessage(event.targetID);
            break;
        case ChatEvent::Kind::DeleteAuthor:
            for (const auto &message : this->getMessageSnapshot())
            {
                if (message->userID == event.targetID)
                {
                    message->flags.set(MessageFlag::Disabled);
                }
            }
            break;
    }
}

void YouTubeChannel::addChatItem(const ChatItem &item)
{
    if (this->findMessageByID(item.id))
    {
        // Already received before a reconnect
        return;
    }

    this->rememberAuthor(item.author);
    auto [message, alert] = makeChatMessage(item, this, this->emotes_);
    if (!message)
    {
        return;
    }
    this->applySimilarityFilters(message);
    this->addMessage(message, MessageContext::Original);
    MessageBuilder::triggerHighlights(this, alert);
}

void YouTubeChannel::replaceChatItem(const QString &targetID,
                                     const ChatItem &item)
{
    const auto existing = this->findMessageByID(targetID);
    if (!existing)
    {
        this->addChatItem(item);
        return;
    }
    if (auto message = makeChatMessage(item, this, this->emotes_).first)
    {
        message->freeze();
        this->replaceMessage(existing, message);
    }
}

void YouTubeChannel::rememberAuthor(const Author &author)
{
    if (this->authors_.size() >= MAX_AUTHORS)
    {
        // Only avatars are lost, and only for people who don't chat again
        this->authors_.clear();
    }
    this->authors_.insert_or_assign(author.login.toLower(), author);
}

void YouTubeChannel::showEmoteNotice()
{
    // The history is put below existing notices, so this would be out of sight
    if (this->status_ != Status::Connecting && !this->emoteNotice_.isEmpty())
    {
        this->addSystemMessage(std::exchange(this->emoteNotice_, {}));
    }
}

void YouTubeChannel::setStatus(Status status)
{
    this->status_ = status;
    this->showEmoteNotice();
    this->statusChanged.invoke();
    // Updates the title and the live indicator of the tab
    this->displayNameChanged.invoke();
}

void YouTubeChannel::notice(const QString &text)
{
    if (this->lastNotice_ == text)
    {
        return;
    }
    this->lastNotice_ = text;
    this->addSystemMessage(text);
}

const QString &YouTubeChannel::twitchEmoteChannel() const
{
    return this->twitchEmoteChannel_;
}

void YouTubeChannel::setTwitchEmoteChannel(const QString &login)
{
    if (this->twitchEmoteChannel_ == login)
    {
        return;
    }
    this->twitchEmoteChannel_ = login;
    this->emotes_ = {};
    const auto path = emoteSettingPath(this->getName());
    if (login.isEmpty())
    {
        pajlada::Settings::SettingManager::gRemoveSetting(path);
    }
    else
    {
        pajlada::Settings::Setting<QString>::set(path, login);
    }
    this->loadTwitchEmotes();
}

void YouTubeChannel::loadTwitchEmotes()
{
    if (this->twitchEmoteChannel_.isEmpty())
    {
        return;
    }

    // This isn't guarded, because reconnecting doesn't affect it
    const auto weak = this->weak_from_this();
    const auto login = this->twitchEmoteChannel_;
    const auto ifCurrent = [weak, login](auto callback) {
        auto shared = weak.lock();
        if (!shared)
        {
            return;
        }
        auto *self = static_cast<YouTubeChannel *>(shared.get());
        if (self->twitchEmoteChannel_ == login)
        {
            callback(*self);
        }
    };

    getHelix()->getUserByName(
        login,
        [weak, ifCurrent](const HelixUser &user) {
            SeventvEmotes::loadChannelEmotes(
                weak, user.id,
                [ifCurrent](EmoteMap &&map, const auto & /*info*/) {
                    ifCurrent([&](auto &self) {
                        self.emotes_.seventv =
                            std::make_shared<const EmoteMap>(std::move(map));
                    });
                },
                false, false);
            BttvEmotes::loadChannel(
                weak, user.id, user.displayName,
                [ifCurrent](EmoteMap &&map) {
                    ifCurrent([&](auto &self) {
                        self.emotes_.bttv =
                            std::make_shared<const EmoteMap>(std::move(map));
                    });
                },
                false, false);
            FfzEmotes::loadChannel(
                weak, user.id,
                [ifCurrent](EmoteMap &&map) {
                    ifCurrent([&](auto &self) {
                        self.emotes_.ffz =
                            std::make_shared<const EmoteMap>(std::move(map));
                    });
                },
                [](auto &&) {}, [](auto &&) {}, [](auto &&) {}, false, false);
        },
        [ifCurrent, login] {
            ifCurrent([&](auto &self) {
                self.emoteNotice_ =
                    u"Couldn't load the emotes of the Twitch channel " % login %
                    u'.';
                self.showEmoteNotice();
            });
        });
}

}  // namespace chatterino
