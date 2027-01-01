// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/TwitchChannel.hpp"

#include "Application.hpp"
#include "common/Common.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"  // IWYU pragma: keep
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/channelpoints/ChannelPointsApi.hpp"
#include "controllers/emotes/EmoteController.hpp"
#include "controllers/notifications/NotificationController.hpp"
#include "controllers/twitch/LiveController.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "messages/Link.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "messages/MessageThread.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/bttv/BttvLiveUpdates.hpp"
#include "providers/bttv/liveupdates/BttvLiveUpdateMessages.hpp"
#include "providers/chatarchive/ChatArchive.hpp"
#include "providers/chatarchive/EarlierLoader.hpp"
#include "providers/emoji/Emojis.hpp"
#include "providers/ffz/FfzBadges.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/recentmessages/Api.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvAPI.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvEventAPI.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/ChannelPointReward.hpp"
#include "providers/twitch/eventsub/Controller.hpp"
#include "providers/twitch/IrcMessageHandler.hpp"
#include "providers/twitch/PubSubManager.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "providers/twitch/TwitchUsers.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "util/FormatTime.hpp"
#include "util/Helpers.hpp"
#include "util/PostToThread.hpp"
#include "util/VectorMessageSink.hpp"
#include "widgets/Window.hpp"

#include <IrcConnection>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QStringBuilder>
#include <QThread>
#include <QCoreApplication>
#include <QTimer>
#include <rapidjson/document.h>

#include <algorithm>
#include <limits>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

using namespace Qt::StringLiterals;

namespace chatterino {

using namespace std::chrono_literals;

namespace detail {

bool isUnknownCommand(const QString &text)
{
    static QRegularExpression isUnknownCommand(
        R"(^(?:\.(?!\.|$)|\/)(?!me(?:\s|$)|\s))",
        QRegularExpression::CaseInsensitiveOption);

    auto match = isUnknownCommand.match(text);

    return match.hasMatch();
}

}  // namespace detail

using detail::isUnknownCommand;

namespace {
const QString MAGIC_MESSAGE_SUFFIX = u" \u034f"_s;

/// milliseconds required to wait before you can create another clip
constexpr int CLIP_CREATION_COOLDOWN = 5000;

// Maximum number of chatters to fetch when refreshing chatters
constexpr auto MAX_CHATTERS_TO_FETCH = 5000;

// From Twitch docs - expected size for a badge (1x)
constexpr QSize BASE_BADGE_SIZE(18, 18);

}  // namespace

TwitchChannel::TwitchChannel(const QString &name)
    : Channel(name, Channel::Type::Twitch)
    , ChannelChatters(*static_cast<Channel *>(this))
    , nameOptions({
          .displayName = name,
          .localizedName = name,
          .actualDisplayName = name,
      })
    , localTwitchEmotes_(std::make_shared<EmoteMap>())
    , bttvEmotes_(std::make_shared<EmoteMap>())
    , ffzEmotes_(std::make_shared<EmoteMap>())
    , seventvEmotes_(std::make_shared<EmoteMap>())
    , nextSharedChatSessionProbe_(QDateTime::currentDateTime())
{
    qCDebug(chatterinoTwitch) << "[TwitchChannel" << name << "] Opened";

    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->twitch.currentUserAboutToChange,
        [this](const auto & /*oldAccount*/, const auto & /*newAccount*/) {
            qCDebug(chatterinoTwitchEventSub)
                << "Current user about to change, drop all eventsub handles in "
                   "preparation"
                << this->roomId();
            this->eventSubChannelChatUserMessageHoldHandle.reset();
            this->eventSubChannelChatUserMessageUpdateHandle.reset();
            this->eventSubChannelModerateHandle.reset();
            this->eventSubAutomodMessageHoldHandle.reset();
            this->eventSubAutomodMessageUpdateHandle.reset();
            this->eventSubSuspiciousUserMessageHandle.reset();
            this->eventSubSuspiciousUserUpdateHandle.reset();
        });

    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->twitch.currentUserChanged, [this] {
            this->setMod(false);
            this->refreshPubSub();
            this->refreshTwitchChannelEmotes(false);
        });

    this->refreshPubSub();
    // We can safely ignore this signal connection since it's a private signal, meaning
    // it will only ever be invoked by TwitchChannel itself
    std::ignore = this->userStateChanged.connect([this] {
        this->refreshPubSub();
    });

    // We can safely ignore this signal connection this has no external dependencies - once the signal
    // is destroyed, it will no longer be able to fire
    std::ignore = this->joined.connect([this]() {
        if (this->disconnected_)
        {
            this->loadRecentMessagesReconnect();
            this->lastConnectedAt_ = std::chrono::system_clock::now();
            this->disconnected_ = false;
        }
        if (!this->joined_)
        {
            this->joined_ = true;
            this->joinedStatusChanged.invoke();
        }
    });

    // timers
    QObject::connect(&this->chattersListTimer_, &QTimer::timeout, [this] {
        this->refreshChatters();
    });

    this->chattersListTimer_.start(5 * 60 * 1000);

    QObject::connect(&this->threadClearTimer_, &QTimer::timeout, [this] {
        // We periodically check for any dangling reply threads that missed
        // being cleaned up on messageRemovedFromStart. This could occur if
        // some other part of the program, like a user card, held a reference
        // to the message.
        //
        // It seems difficult to actually replicate a situation where things
        // are actually cleaned up, but I've verified that cleanups DO happen.
        this->cleanUpReplyThreads();
    });
    this->threadClearTimer_.start(5 * 60 * 1000);

    QObject::connect(&this->nextSharedChatSessionUpdateTimer_, &QTimer::timeout,
                     &this->lifetimeGuard_, [this] {
                         this->refreshSharedChatSessionState();
                     });

    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->twitch.emotesReloaded,
        [this](auto *caller, const auto &result) {
            if (result)
            {
                // emotes were reloaded - clear follower emotes if the user is
                // now subscribed to the streamer
                if (!this->localTwitchEmotes_.get()->empty() &&
                    getApp()->getAccounts()->twitch.getCurrent()->hasEmoteSet(
                        EmoteSetId{this->localTwitchEmoteSetID_.get()}))
                {
                    this->localTwitchEmotes_.set(std::make_shared<EmoteMap>());
                }

                if (caller == this)
                {
                    this->addSystemMessage(
                        "Twitch subscriber emotes reloaded.");
                }
                return;
            }

            if (caller == this || caller == nullptr)
            {
                this->addSystemMessage(
                    u"Failed to load Twitch subscriber emotes: " %
                    result.error());
            }
        });

    QObject::connect(&this->sendWaitTimer_, &QTimer::timeout,
                     &this->lifetimeGuard_, [this] {
                         this->syncSendWaitTimer();
                     });

    // debugging
#if 0
    for (int i = 0; i < 1000; i++) {
        this->addSystemMessage("asef");
    }
#endif
}

TwitchChannel::~TwitchChannel()
{
    if (isAppAboutToQuit())
    {
        return;
    }

    getApp()->getTwitch()->dropSeventvChannel(this->seventvUserID_,
                                              this->seventvEmoteSetID_);

    if (getApp()->getBttvLiveUpdates())
    {
        getApp()->getBttvLiveUpdates()->partChannel(this->roomId());
    }

    if (getApp()->getSeventvEventAPI())
    {
        getApp()->getSeventvEventAPI()->unsubscribeTwitchChannel(
            this->roomId());
    }

    this->destroyed.invoke();
}

std::shared_ptr<TwitchChannel> TwitchChannel::sharedFromThis()
{
    return std::static_pointer_cast<TwitchChannel>(this->shared_from_this());
}

std::weak_ptr<TwitchChannel> TwitchChannel::weakFromThis()
{
    return this->sharedFromThis();
}

void TwitchChannel::initialize()
{
    this->refreshChatters();
    this->refreshBadges();
}

bool TwitchChannel::isEmpty() const
{
    return this->getName().isEmpty();
}

bool TwitchChannel::canSendMessage() const
{
    return !this->isEmpty();
}

const QString &TwitchChannel::getDisplayName() const
{
    return this->nameOptions.displayName;
}

void TwitchChannel::setDisplayName(const QString &name)
{
    this->nameOptions.displayName = name;
}

const QString &TwitchChannel::getLocalizedName() const
{
    return this->nameOptions.localizedName;
}

void TwitchChannel::setLocalizedName(const QString &name)
{
    this->nameOptions.localizedName = name;
}

void TwitchChannel::refreshTwitchChannelEmotes(bool manualRefresh)
{
    if (getApp()->isTest())
    {
        return;
    }

    if (manualRefresh)
    {
        getApp()->getAccounts()->twitch.getCurrent()->reloadEmotes(this);
    }

    // Twitch's 'Get User Emotes' doesn't assigns a different set-ID to follower
    // emotes compared to subscriber emotes.
    QString setID = TWITCH_SUB_EMOTE_SET_PREFIX % this->roomId();
    this->localTwitchEmoteSetID_.set(setID);
    if (getApp()->getAccounts()->twitch.getCurrent()->hasEmoteSet(
            EmoteSetId{setID}))
    {
        this->localTwitchEmotes_.set(std::make_shared<EmoteMap>());
        return;
    }

    auto makeEmotes = [](const auto &emotes) {
        EmoteMap map;
        for (const auto &emote : emotes)
        {
            if (emote.type != u"follower")
            {
                continue;
            }
            map.emplace(
                EmoteName{emote.name},
                getApp()->getEmotes()->getTwitchEmotes()->getOrCreateEmote(
                    EmoteId{emote.id}, EmoteName{emote.name}));
        }
        return map;
    };

    getHelix()->getFollowedChannel(
        getApp()->getAccounts()->twitch.getCurrent()->getUserId(),
        this->roomId(), nullptr,
        [weak{this->weakFromThis()}, makeEmotes](const auto &chan) {
            auto self = weak.lock();
            if (!self || !chan)
            {
                return;
            }
            getHelix()->getChannelEmotes(
                self->roomId(),
                [weak, makeEmotes](const auto &emotes) {
                    auto self = weak.lock();
                    if (!self)
                    {
                        return;
                    }

                    self->localTwitchEmotes_.set(
                        std::make_shared<EmoteMap>(makeEmotes(emotes)));
                },
                [weak] {
                    auto self = weak.lock();
                    if (!self)
                    {
                        return;
                    }
                    self->addSystemMessage("Failed to load follower emotes.");
                });
        },
        [](const auto &error) {
            qCWarning(chatterinoTwitch)
                << "Failed to get following status:" << error;
        });
}

void TwitchChannel::refreshBTTVChannelEmotes(bool manualRefresh)
{
    if (!Settings::instance().enableBTTVChannelEmotes)
    {
        this->bttvEmotes_.set(EMPTY_EMOTE_MAP);
        return;
    }

    bool cacheHit = readProviderEmotesCache(
        this->roomId(), "betterttv",
        [weak = this->weakFromThis()](const auto &jsonDoc) {
            if (auto shared = weak.lock())
            {
                auto emoteMap = bttv::detail::parseChannelEmotes(
                    jsonDoc.object(), shared->getLocalizedName());
                shared->setBttvEmotes(
                    std::make_shared<const EmoteMap>(emoteMap));
            }
        });

    BttvEmotes::loadChannel(
        this->weak_from_this(), this->roomId(), this->getLocalizedName(),
        [weak = this->weakFromThis()](auto &&emoteMap) {
            if (auto shared = weak.lock())
            {
                shared->setBttvEmotes(
                    std::make_shared<const EmoteMap>(emoteMap));
            }
        },
        manualRefresh, cacheHit);
}

void TwitchChannel::refreshFFZChannelEmotes(bool manualRefresh)
{
    if (!Settings::instance().enableFFZChannelEmotes)
    {
        this->ffzEmotes_.set(EMPTY_EMOTE_MAP);
        return;
    }

    bool cacheHit = readProviderEmotesCache(
        this->roomId(), "frankerfacez", [this](const auto &jsonDoc) {
            auto emoteMap = ffz::detail::parseChannelEmotes(jsonDoc.object());
            this->setFfzEmotes(std::make_shared<const EmoteMap>(emoteMap));
        });

    FfzEmotes::loadChannel(
        this->weak_from_this(), this->roomId(),
        [weak = this->weakFromThis()](auto &&emoteMap) {
            if (auto shared = weak.lock())
            {
                shared->setFfzEmotes(
                    std::make_shared<const EmoteMap>(emoteMap));
            }
        },
        [weak = this->weakFromThis()](auto &&modBadge) {
            if (auto shared = weak.lock())
            {
                shared->ffzCustomModBadge_.set(
                    std::forward<decltype(modBadge)>(modBadge));
            }
        },
        [weak = this->weakFromThis()](auto &&vipBadge) {
            if (auto shared = weak.lock())
            {
                shared->ffzCustomVipBadge_.set(
                    std::forward<decltype(vipBadge)>(vipBadge));
            }
        },
        [weak = this->weakFromThis()](auto &&channelBadges) {
            if (auto shared = weak.lock())
            {
                shared->tgFfzChannelBadges_.guard();
                shared->ffzChannelBadges_ =
                    std::forward<decltype(channelBadges)>(channelBadges);
            }
        },
        manualRefresh, cacheHit);
}

void TwitchChannel::refreshSevenTVChannelEmotes(bool manualRefresh)
{
    if (!Settings::instance().enableSevenTVChannelEmotes)
    {
        this->seventvEmotes_.set(EMPTY_EMOTE_MAP);
        return;
    }

    bool cacheHit = readProviderEmotesCache(
        this->roomId(), "seventv", [this](auto jsonDoc) {
            const auto json = jsonDoc.object();
            const auto emoteSet = json["emote_set"].toObject();
            const auto parsedEmotes = emoteSet["emotes"].toArray();
            auto emoteMap = seventv::detail::parseEmotes(parsedEmotes, false);
            this->setSeventvEmotes(std::make_shared<const EmoteMap>(emoteMap));
        });

    SeventvEmotes::loadChannelEmotes(
        this->weak_from_this(), this->roomId(),
        [weak = this->weakFromThis()](auto &&emoteMap,
                                      const auto &channelInfo) {
            if (auto shared = weak.lock())
            {
                shared->setSeventvEmotes(
                    std::make_shared<const EmoteMap>(emoteMap));
                shared->updateSeventvData(channelInfo.userID,
                                          channelInfo.emoteSetID);
                shared->seventvUserTwitchConnectionIndex_ =
                    channelInfo.twitchConnectionIndex;
            }
        },
        manualRefresh, cacheHit);
}

void TwitchChannel::setBttvEmotes(std::shared_ptr<const EmoteMap> &&map)
{
    this->bttvEmotes_.set(std::move(map));
}

void TwitchChannel::setFfzEmotes(std::shared_ptr<const EmoteMap> &&map)
{
    this->ffzEmotes_.set(std::move(map));
}

void TwitchChannel::setSeventvEmotes(std::shared_ptr<const EmoteMap> &&map)
{
    this->seventvEmotes_.set(std::move(map));
}

void TwitchChannel::addQueuedRedemption(const QString &rewardId,
                                        const QString &originalContent,
                                        Communi::IrcMessage *message)
{
    this->waitingRedemptions_.push_back({
        .rewardID = rewardId,
        .originalContent = originalContent,
        .message = {message->clone(), {}},
    });
}

void TwitchChannel::addChannelPointReward(const ChannelPointReward &reward)
{
    assertInGuiThread();

    if (!reward.isUserInputRequired)
    {
        const auto [msg, highlights] =
            MessageBuilder::makeChannelPointRewardMessage(
                reward, this->isMod(), this->isBroadcaster(), this);
        this->addMessage(msg, MessageContext::Original);
        MessageBuilder::triggerHighlights(this, highlights);
        return;
    }

    bool result = false;
    {
        auto channelPointRewards = this->channelPointRewards_.access();
        result = channelPointRewards->try_emplace(reward.id, reward).second;
    }
    if (result)
    {
        const auto &channelName = this->getName();
        qCDebug(chatterinoTwitch)
            << "[TwitchChannel" << channelName
            << "] Channel point reward added:" << reward.id << ","
            << reward.title << "," << reward.isUserInputRequired;

        auto *server = getApp()->getTwitch();
        auto it = std::remove_if(
            this->waitingRedemptions_.begin(), this->waitingRedemptions_.end(),
            [&](const QueuedRedemption &msg) {
                if (reward.id == msg.rewardID)
                {
                    VectorMessageSink sink(
                        MessageSinkTrait::AddMentionsToGlobalChannel);
                    IrcMessageHandler::addMessage(msg.message.get(), sink, this,
                                                  msg.originalContent, *server,
                                                  AddMessageArgs{});
                    if (sink.messages().empty())
                    {
                        return true;
                    }
                    MessagePtr next = sink.messages().back();
                    auto prev = this->findMessageByID(next->id);
                    if (!prev)
                    {
                        // message gone
                        this->addMessage(next, MessageContext::Repost);
                        return true;
                    }
                    this->replaceMessage(prev, next);
                    return true;
                }
                return false;
            });
        this->waitingRedemptions_.erase(it, this->waitingRedemptions_.end());
    }
}

void TwitchChannel::addKnownChannelPointReward(const ChannelPointReward &reward)
{
    assert(getApp()->isTest());

    auto channelPointRewards = this->channelPointRewards_.access();
    channelPointRewards->try_emplace(reward.id, reward);
}

bool TwitchChannel::isChannelPointRewardKnown(const QString &rewardId)
{
    const auto &pointRewards = this->channelPointRewards_.accessConst();
    const auto &it = pointRewards->find(rewardId);
    return it != pointRewards->end();
}

std::optional<ChannelPointReward> TwitchChannel::channelPointReward(
    const QString &rewardId) const
{
    auto rewards = this->channelPointRewards_.accessConst();
    auto it = rewards->find(rewardId);

    if (it == rewards->end())
    {
        return std::nullopt;
    }
    return it->second;
}

void TwitchChannel::updateStreamStatus(
    const std::optional<HelixStream> &helixStream, bool isInitialUpdate)
{
    if (helixStream)
    {
        auto stream = *helixStream;
        if (!stream.userName.isEmpty())
        {
            this->updateDisplayName(stream.userName);
        }
        {
            auto status = this->streamStatus_.access();
            status->streamId = stream.id;
            status->viewerCount = stream.viewerCount;
            status->gameId = stream.gameId;
            status->game = stream.gameName;
            status->title = stream.title;
            QDateTime since =
                QDateTime::fromString(stream.startedAt, Qt::ISODate);
            auto diff = since.secsTo(QDateTime::currentDateTime());
            status->uptime = QString::number(diff / 3600) + "h " +
                             QString::number(diff % 3600 / 60) + "m";
            status->uptimeSeconds = diff;
            status->startedAt = since;

            status->rerun = false;
            status->streamType = stream.type;
            for (const auto &tag : stream.tags)
            {
                if (QString::compare(tag, "Rerun", Qt::CaseInsensitive) == 0)
                {
                    status->rerun = true;
                    status->streamType = "rerun";
                    break;
                }
            }
        }
        if (this->setLive(true))
        {
            this->onLiveStatusChanged(true, isInitialUpdate);
        }
        this->streamStatusChanged.invoke();
    }
    else
    {
        if (this->setLive(false))
        {
            this->onLiveStatusChanged(false, isInitialUpdate);
            this->streamStatusChanged.invoke();
        }
    }
}

void TwitchChannel::onLiveStatusChanged(bool isLive, bool isInitialUpdate)
{
    // Similar code exists in NotificationController::updateFakeChannel.
    // Since we're a TwitchChannel, we also send a message here.
    const HelixMinimalUser channel{
        .id = this->roomId(),
        .login = this->getName(),
        .displayName = this->nameOptions.actualDisplayName,
    };
    if (isLive)
    {
        qCDebug(chatterinoTwitch).nospace().noquote()
            << "[TwitchChannel " << this->getName() << "] Online";

        QString streamId;
        QString title;
        {
            const auto streamStatus = this->accessStreamStatus();
            streamId = streamStatus->streamId;
            title = streamStatus->title;
        }
        getApp()->getNotifications()->notifyTwitchChannelLive({
            .channelId = this->roomId(),
            .streamId = streamId,
            .channelName = this->getName(),
            .displayName = channel.displayName,
            .title = title,
            .isInitialUpdate = isInitialUpdate,
        });

        // Channel live message
        this->addMessage(
            MessageBuilder::makeLiveMessage(
                channel, title,
                {MessageFlag::System, MessageFlag::DoNotTriggerNotification}),
            MessageContext::Original);
    }
    else
    {
        qCDebug(chatterinoTwitch).nospace().noquote()
            << "[TwitchChannel " << this->getName() << "] Offline";

        // Channel offline message
        this->addMessage(MessageBuilder::makeOfflineSystemMessage(channel),
                         MessageContext::Original);

        getApp()->getNotifications()->notifyTwitchChannelOffline(
            this->roomId());
    }
};

void TwitchChannel::updateStreamTitle(const QString &title)
{
    {
        auto status = this->streamStatus_.access();
        if (status->title == title)
        {
            // Title has not changed
            return;
        }
        status->title = title;
    }
    this->streamStatusChanged.invoke();
}

void TwitchChannel::updateDisplayName(const QString &displayName)
{
    if (displayName == this->nameOptions.actualDisplayName)
    {
        // Display name has not changed
        return;
    }

    // Display name has changed

    this->nameOptions.actualDisplayName = displayName;

    if (QString::compare(displayName, this->getName(), Qt::CaseInsensitive) ==
        0)
    {
        // Display name is only a case variation of the login name
        this->setDisplayName(displayName);

        this->setLocalizedName(displayName);
    }
    else
    {
        // Display name contains Chinese, Japanese, or Korean characters
        this->setDisplayName(this->getName());

        this->setLocalizedName(
            QString("%1(%2)").arg(this->getName()).arg(displayName));
    }

    this->addRecentChatter(this->getDisplayName());

    this->displayNameChanged.invoke();
}

void TwitchChannel::showLoginMessage()
{
    const auto linkColor = MessageColor(MessageColor::Link);
    const auto accountsLink = Link(Link::OpenAccountsPage, QString());
    const auto currentUser = getApp()->getAccounts()->twitch.getCurrent();
    const auto expirationText =
        QStringLiteral("You need to log in to send messages. You can link your "
                       "Twitch account");
    const auto loginPromptText = QStringLiteral("in the settings.");

    auto builder = MessageBuilder();
    builder.message().flags.set(MessageFlag::System);
    builder.message().flags.set(MessageFlag::DoNotTriggerNotification);

    builder.emplace<TimestampElement>();
    builder.emplace<TextElement>(expirationText, MessageElementFlag::Text,
                                 MessageColor::System);
    builder
        .emplace<TextElement>(loginPromptText, MessageElementFlag::Text,
                              linkColor)
        ->setLink(accountsLink);

    this->addMessage(builder.release(), MessageContext::Original);
}

void TwitchChannel::roomIdChanged()
{
    if (getApp()->isTest())
    {
        return;
    }
    this->refreshPubSub();
    this->refreshBadges();
    this->refreshCheerEmotes();
    this->refreshTwitchChannelEmotes(false);
    this->refreshFFZChannelEmotes(false);
    this->refreshBTTVChannelEmotes(false);
    this->refreshSevenTVChannelEmotes(false);
    this->joinBttvChannel();
    this->listenSevenTVCosmetics();
    getApp()->getTwitchLiveController()->add(this->sharedFromThis());
    this->refreshPinnedMessage();
}

QString TwitchChannel::prepareMessage(const QString &message) const
{
    auto *app = getApp();
    QString parsedMessage =
        app->getEmotes()->getEmojis()->replaceShortCodes(message);

    parsedMessage = parsedMessage.simplified();

    if (parsedMessage.isEmpty())
    {
        return "";
    }

    if (!this->hasHighRateLimit())
    {
        if (getSettings()->allowDuplicateMessages)
        {
            if (parsedMessage == this->lastSentMessage_)
            {
                auto spaceIndex = parsedMessage.indexOf(' ');
                // If the message starts with either '/' or '.' Twitch will treat it as a command, omitting
                // first space and only rest of the arguments treated as actual message content
                // In cases when user sends a message like ". .a b" first character and first space are omitted as well
                bool ignoreFirstSpace =
                    parsedMessage.at(0) == '/' || parsedMessage.at(0) == '.';
                if (ignoreFirstSpace)
                {
                    spaceIndex = parsedMessage.indexOf(' ', spaceIndex + 1);
                }

                if (spaceIndex == -1)
                {
                    // no spaces found, fall back to old magic character
                    parsedMessage.append(MAGIC_MESSAGE_SUFFIX);
                }
                else
                {
                    // replace the space we found in spaceIndex with two spaces
                    parsedMessage.replace(spaceIndex, 1, "  ");
                }
            }
        }
    }

    return parsedMessage;
}

void TwitchChannel::sendMessage(const QString &message)
{
    auto *app = getApp();
    if (!app->getAccounts()->twitch.isLoggedIn())
    {
        if (!message.isEmpty())
        {
            this->showLoginMessage();
        }

        return;
    }

    qCDebug(chatterinoTwitch)
        << "[TwitchChannel" << this->getName() << "] Send message:" << message;

    // Do last message processing
    QString parsedMessage = this->prepareMessage(message);
    if (parsedMessage.isEmpty())
    {
        return;
    }

    if (getSettings()->shouldSendHelixChat() && isUnknownCommand(parsedMessage))
    {
        this->addSystemMessage(QString("%1 is not a known command.")
                                   .arg(parsedMessage.split(' ').first()));
        return;
    }

    bool messageSent = false;
    this->sendMessageSignal.invoke(parsedMessage, messageSent);
    this->updateBttvActivity();
    this->updateSevenTVActivity();

    if (messageSent)
    {
        qCDebug(chatterinoTwitch) << "sent";
        this->lastSentMessage_ = parsedMessage;
    }
}

void TwitchChannel::sendReply(const QString &message, const QString &replyId)
{
    auto *app = getApp();
    if (!app->getAccounts()->twitch.isLoggedIn())
    {
        if (!message.isEmpty())
        {
            this->showLoginMessage();
        }

        return;
    }

    qCDebug(chatterinoTwitch) << "[TwitchChannel" << this->getName()
                              << "] Send reply message:" << message;

    // Do last message processing
    QString parsedMessage = this->prepareMessage(message);
    if (parsedMessage.isEmpty())
    {
        return;
    }

    if (getSettings()->shouldSendHelixChat() && isUnknownCommand(parsedMessage))
    {
        this->addSystemMessage(QString("%1 is not a known command.")
                                   .arg(parsedMessage.split(' ').first()));
        return;
    }

    bool messageSent = false;
    this->sendReplySignal.invoke(parsedMessage, replyId, messageSent);

    if (messageSent)
    {
        qCDebug(chatterinoTwitch) << "sent";
        this->lastSentMessage_ = parsedMessage;
    }
}

bool TwitchChannel::isMod() const
{
    return this->mod_;
}

bool TwitchChannel::isVip() const
{
    return this->vip_;
}

bool TwitchChannel::isStaff() const
{
    return this->staff_;
}

void TwitchChannel::setMod(bool value)
{
    if (this->mod_ != value)
    {
        this->mod_ = value;

        this->userStateChanged.invoke();

        if (value)
        {
            // Gained mod privileges - fetch the current pin
            this->refreshPinnedMessage();
        }
    }
}

void TwitchChannel::setVIP(bool value)
{
    if (this->vip_ != value)
    {
        this->vip_ = value;

        this->userStateChanged.invoke();
    }
}

void TwitchChannel::setStaff(bool value)
{
    if (this->staff_ != value)
    {
        this->staff_ = value;

        this->userStateChanged.invoke();
    }
}

bool TwitchChannel::isBroadcaster() const
{
    auto *app = getApp();

    return this->getName() ==
           app->getAccounts()->twitch.getCurrent()->getUserName();
}

bool TwitchChannel::hasHighRateLimit() const
{
    return this->isMod() || this->isBroadcaster() || this->isVip();
}

bool TwitchChannel::canReconnect() const
{
    return true;
}

void TwitchChannel::reconnect()
{
    getApp()->getTwitch()->connect();
}

QString TwitchChannel::getCurrentStreamID() const
{
    auto streamStatus = this->accessStreamStatus();
    if (streamStatus->live)
    {
        return streamStatus->streamId;
    }

    return {};
}

QString TwitchChannel::roomId() const
{
    return *this->roomID_.access();
}

void TwitchChannel::setRoomId(const QString &id)
{
    if (*this->roomID_.accessConst() != id)
    {
        *this->roomID_.access() = id;
        // This is intended for tests and benchmarks. See comment in constructor.
        if (!getApp()->isTest())
        {
            this->roomIdChanged();
            this->loadRecentMessages();
        }
        this->disconnected_ = false;
        this->lastConnectedAt_ = std::chrono::system_clock::now();
    }
}

SharedAccessGuard<const TwitchChannel::RoomModes>
    TwitchChannel::accessRoomModes() const
{
    return this->roomModes.accessConst();
}

void TwitchChannel::setRoomModes(const RoomModes &newRoomModes)
{
    this->roomModes = newRoomModes;

    // Clear send wait timer when slow mode is disabled
    if (newRoomModes.slowMode == 0)
    {
        this->setSendWait(newRoomModes.slowMode);
    }

    this->roomModesChanged.invoke();
}

bool TwitchChannel::isLive() const
{
    return this->streamStatus_.accessConst()->live;
}

bool TwitchChannel::isRerun() const
{
    return this->streamStatus_.accessConst()->rerun;
}

SharedAccessGuard<const TwitchChannel::StreamStatus>
    TwitchChannel::accessStreamStatus() const
{
    return this->streamStatus_.accessConst();
}

std::optional<EmotePtr> TwitchChannel::twitchEmote(EmoteNameView name) const
{
    auto emotes = this->localTwitchEmotes();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return getApp()->getAccounts()->twitch.getCurrent()->twitchEmote(name);
    }
    return it->second;
}

std::optional<EmotePtr> TwitchChannel::bttvEmote(EmoteNameView name) const
{
    auto emotes = this->bttvEmotes_.get();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<EmotePtr> TwitchChannel::ffzEmote(EmoteNameView name) const
{
    auto emotes = this->ffzEmotes_.get();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<EmotePtr> TwitchChannel::seventvEmote(EmoteNameView name) const
{
    auto emotes = this->seventvEmotes_.get();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::shared_ptr<const EmoteMap> TwitchChannel::localTwitchEmotes() const
{
    return this->localTwitchEmotes_.get();
}

std::shared_ptr<const EmoteMap> TwitchChannel::bttvEmotes() const
{
    return this->bttvEmotes_.get();
}

std::shared_ptr<const EmoteMap> TwitchChannel::ffzEmotes() const
{
    return this->ffzEmotes_.get();
}

std::shared_ptr<const EmoteMap> TwitchChannel::seventvEmotes() const
{
    return this->seventvEmotes_.get();
}

const QString &TwitchChannel::seventvUserID() const
{
    return this->seventvUserID_;
}
const QString &TwitchChannel::seventvEmoteSetID() const
{
    return this->seventvEmoteSetID_;
}

void TwitchChannel::joinBttvChannel() const
{
    if (getApp()->getBttvLiveUpdates())
    {
        const auto currentAccount =
            getApp()->getAccounts()->twitch.getCurrent();
        QString userID;
        if (currentAccount && !currentAccount->isAnon())
        {
            userID = currentAccount->getUserId();
        }
        getApp()->getBttvLiveUpdates()->joinChannel(this->roomId(), userID);
    }
}

void TwitchChannel::addBttvEmote(
    const BttvLiveUpdateEmoteUpdateAddMessage &message)
{
    auto emote = BttvEmotes::addEmote(this->getDisplayName(), this->bttvEmotes_,
                                      message);

    this->addOrReplaceLiveUpdatesAddRemove(true, "BTTV", QString() /*actor*/,
                                           emote->name.string);
}

void TwitchChannel::updateBttvEmote(
    const BttvLiveUpdateEmoteUpdateAddMessage &message)
{
    auto updated = BttvEmotes::updateEmote(this->getDisplayName(),
                                           this->bttvEmotes_, message);
    if (!updated)
    {
        return;
    }

    const auto [oldEmote, newEmote] = *updated;
    if (oldEmote->name == newEmote->name)
    {
        return;  // only the creator changed
    }

    auto builder = MessageBuilder(liveUpdatesUpdateEmoteMessage, "BTTV",
                                  QString() /* actor */, newEmote->name.string,
                                  oldEmote->name.string);
    this->addMessage(builder.release(), MessageContext::Original);
}

void TwitchChannel::removeBttvEmote(
    const BttvLiveUpdateEmoteRemoveMessage &message)
{
    auto removed = BttvEmotes::removeEmote(this->bttvEmotes_, message);
    if (!removed)
    {
        return;
    }

    this->addOrReplaceLiveUpdatesAddRemove(false, "BTTV", QString() /*actor*/,
                                           (*removed)->name.string);
}

void TwitchChannel::addSeventvEmote(
    const seventv::eventapi::EmoteAddDispatch &dispatch)
{
    if (!SeventvEmotes::addEmote(this->seventvEmotes_, dispatch))
    {
        return;
    }

    this->addOrReplaceLiveUpdatesAddRemove(
        true, "7TV", dispatch.actorName, dispatch.emoteJson["name"].toString());
}

void TwitchChannel::updateSeventvEmote(
    const seventv::eventapi::EmoteUpdateDispatch &dispatch)
{
    if (!SeventvEmotes::updateEmote(this->seventvEmotes_, dispatch))
    {
        return;
    }

    auto builder =
        MessageBuilder(liveUpdatesUpdateEmoteMessage, "7TV", dispatch.actorName,
                       dispatch.emoteName, dispatch.oldEmoteName);
    this->addMessage(builder.release(), MessageContext::Original);
}

void TwitchChannel::removeSeventvEmote(
    const seventv::eventapi::EmoteRemoveDispatch &dispatch)
{
    auto removed = SeventvEmotes::removeEmote(this->seventvEmotes_, dispatch);
    if (!removed)
    {
        return;
    }

    this->addOrReplaceLiveUpdatesAddRemove(false, "7TV", dispatch.actorName,
                                           (*removed)->name.string);
}

void TwitchChannel::updateSeventvUser(
    const seventv::eventapi::UserConnectionUpdateDispatch &dispatch)
{
    if (dispatch.connectionIndex != this->seventvUserTwitchConnectionIndex_)
    {
        // A different connection was updated
        return;
    }

    this->updateSeventvData(this->seventvUserID_, dispatch.emoteSetID);
    SeventvEmotes::getEmoteSet(
        dispatch.emoteSetID,
        [weak = this->weakFromThis(), dispatch](auto &&emotes,
                                                const auto &name) {
            postToThread([weak, dispatch, emotes, name]() {
                if (auto shared = weak.lock())
                {
                    shared->seventvEmotes_.set(
                        std::make_shared<EmoteMap>(emotes));
                    auto builder =
                        MessageBuilder(liveUpdatesUpdateEmoteSetMessage, "7TV",
                                       dispatch.actorName, name);
                    shared->addMessage(builder.release(),
                                       MessageContext::Original);
                }
            });
        },
        [weak = this->weakFromThis()](const auto &reason) {
            postToThread([weak, reason]() {
                if (auto shared = weak.lock())
                {
                    shared->seventvEmotes_.set(EMPTY_EMOTE_MAP);
                    shared->addSystemMessage(
                        QString("Failed updating 7TV emote set (%1).")
                            .arg(reason));
                }
            });
        });
}

void TwitchChannel::updateSeventvData(const QString &newUserID,
                                      const QString &newEmoteSetID)
{
    if (this->seventvUserID_ == newUserID &&
        this->seventvEmoteSetID_ == newEmoteSetID)
    {
        return;
    }

    const auto oldUserID = makeConditionedOptional(
        !this->seventvUserID_.isEmpty() && this->seventvUserID_ != newUserID,
        this->seventvUserID_);
    const auto oldEmoteSetID =
        makeConditionedOptional(!this->seventvEmoteSetID_.isEmpty() &&
                                    this->seventvEmoteSetID_ != newEmoteSetID,
                                this->seventvEmoteSetID_);

    this->seventvUserID_ = newUserID;
    this->seventvEmoteSetID_ = newEmoteSetID;
    runInGuiThread([this, oldUserID, oldEmoteSetID]() {
        if (getApp()->getSeventvEventAPI())
        {
            getApp()->getSeventvEventAPI()->subscribeUser(
                this->seventvUserID_, this->seventvEmoteSetID_);

            if (oldUserID || oldEmoteSetID)
            {
                getApp()->getTwitch()->dropSeventvChannel(
                    oldUserID.value_or(QString()),
                    oldEmoteSetID.value_or(QString()));
            }
        }
    });
}

void TwitchChannel::addOrReplaceLiveUpdatesAddRemove(bool isEmoteAdd,
                                                     const QString &platform,
                                                     const QString &actor,
                                                     const QString &emoteName,
                                                     const QDateTime &now)
{
    if (this->tryReplaceLastLiveUpdateAddOrRemove(
            isEmoteAdd ? MessageFlag::LiveUpdatesAdd
                       : MessageFlag::LiveUpdatesRemove,
            platform, actor, emoteName, now))
    {
        return;
    }

    this->lastLiveUpdateEmoteNames_ = {emoteName};

    MessagePtr msg;
    if (isEmoteAdd)
    {
        msg = MessageBuilder(liveUpdatesAddEmoteMessage, platform, actor,
                             this->lastLiveUpdateEmoteNames_, now)
                  .release();
    }
    else
    {
        msg = MessageBuilder(liveUpdatesRemoveEmoteMessage, platform, actor,
                             this->lastLiveUpdateEmoteNames_, now)
                  .release();
    }
    this->lastLiveUpdateEmotePlatform_ = platform;
    this->lastLiveUpdateMessage_ = msg;
    this->lastLiveUpdateEmoteActor_ = actor;
    this->addMessage(msg, MessageContext::Original);
}

bool TwitchChannel::tryReplaceLastLiveUpdateAddOrRemove(
    MessageFlag op, const QString &platform, const QString &actor,
    const QString &emoteName, const QDateTime &now)
{
    if (this->lastLiveUpdateEmotePlatform_ != platform)
    {
        return false;
    }
    auto last = this->lastLiveUpdateMessage_.lock();
    if (!last || !last->flags.has(op) || last->timestamp < now.addSecs(-5) ||
        last->loginName != actor)
    {
        return false;
    }
    // Update the message
    this->lastLiveUpdateEmoteNames_.push_back(emoteName);

    auto makeReplacement = [&](MessageFlag op) -> MessageBuilder {
        if (op == MessageFlag::LiveUpdatesAdd)
        {
            return {
                liveUpdatesAddEmoteMessage,      platform, last->loginName,
                this->lastLiveUpdateEmoteNames_, now,
            };
        }

        // op == RemoveEmoteMessage
        return {
            liveUpdatesRemoveEmoteMessage,   platform, last->loginName,
            this->lastLiveUpdateEmoteNames_, now,
        };
    };

    auto replacement = makeReplacement(op);

    replacement->flags = last->flags;

    auto msg = replacement.release();
    this->lastLiveUpdateMessage_ = msg;
    this->replaceMessage(last, msg);

    return true;
}

void TwitchChannel::messageRemovedFromStart(const MessagePtr &msg)
{
    if (msg->replyThread)
    {
        if (msg->replyThread->liveCount(msg) == 0)
        {
            this->threads_.erase(msg->replyThread->rootId());
        }
    }
}

void TwitchChannel::messagesAdded(std::span<const MessagePtr> messages)
{
    // Most messages aren't replies
    if (std::ranges::none_of(messages, [](const auto &msg) {
            return msg->replyThread != nullptr;
        }))
    {
        return;
    }

    std::unordered_map<QString, size_t> newReplies;
    for (const auto &msg : messages)
    {
        // Channels that only show messages of another one (like the reply
        // thread popup) don't have threads. Counting there again would be
        // wrong.
        if (!msg->replyThread ||
            !this->threads_.contains(msg->replyThread->rootId()))
        {
            continue;
        }

        const auto &rootID = msg->replyThread->rootId();
        ++newReplies[rootID];
        if (msg->replyParent && msg->replyParent->id != rootID)
        {
            ++newReplies[msg->replyParent->id];
        }
    }
    if (newReplies.empty())
    {
        return;
    }

    bool changed = false;
    bool changedMentions = false;
    const auto addReplies = [&](const Message &msg, size_t count) {
        msg.replyCount = static_cast<uint16_t>(std::min<size_t>(
            msg.replyCount + count, std::numeric_limits<uint16_t>::max()));
        changed = true;
        changedMentions |= msg.flags.has(MessageFlag::Highlighted);
    };

    // In a loaded history, the messages are usually next to their replies.
    // Looking there first avoids a search through the channel for each one.
    if (messages.size() > 1)
    {
        for (const auto &msg : messages | std::views::reverse)
        {
            const auto it = newReplies.find(msg->id);
            if (it == newReplies.end())
            {
                continue;
            }
            addReplies(*msg, it->second);
            newReplies.erase(it);
            if (newReplies.empty())
            {
                break;
            }
        }
    }
    for (const auto &[id, count] : newReplies)
    {
        // Not `MessageThread::root()`: that one may have been replaced
        if (const auto msg = this->findMessageByID(id))
        {
            addReplies(*msg, count);
        }
    }

    if (changed)
    {
        this->replyCountsChanged.invoke();
    }
    if (changedMentions)
    {
        getApp()
            ->getTwitch()
            ->getMentionsChannel()
            ->replyCountsChanged.invoke();
    }
}

bool TwitchChannel::setLive(bool newLiveStatus)
{
    auto guard = this->streamStatus_.access();
    if (guard->live == newLiveStatus)
    {
        return false;
    }
    guard->live = newLiveStatus;
    if (!newLiveStatus)
    {
        // A rerun is just a fancy livestream
        guard->rerun = false;
    }

    return true;
}

void TwitchChannel::markConnected()
{
    if (this->lastConnectedAt_.has_value() && !this->disconnected_)
    {
        this->lastConnectedAt_ = std::chrono::system_clock::now();
    }
}

bool TwitchChannel::isJoined() const
{
    return this->joined_ || this->getName().startsWith("/");
}

void TwitchChannel::markDisconnected()
{
    if (this->joined_)
    {
        this->joined_ = false;
        this->joinedStatusChanged.invoke();
    }

    if (this->roomId().isEmpty())
    {
        // we were never joined in the first place
        return;
    }

    this->disconnected_ = true;
}

namespace {

/// The history loaded on connect reaches at least this far back
constexpr qint64 ARCHIVE_HISTORY_SPAN_MS = 15LL * 60 * 1000;
constexpr int ARCHIVE_PAGE_LINES = 5000;
/// How long the history waits for the list of archived channels
constexpr int ARCHIVE_CHANNELS_WAIT_MS = 4000;
/// Up to this many loaded messages, all their ids are compared against the
/// archive's history to drop the ones that already arrived live
constexpr size_t ARCHIVE_DEDUPE_MESSAGES = 5000;

std::shared_ptr<const std::unordered_set<QString>> loadedMessageIDs(
    const Channel &channel)
{
    auto ids = std::make_shared<std::unordered_set<QString>>();
    if (channel.countMessages() > ARCHIVE_DEDUPE_MESSAGES)
    {
        return ids;
    }
    for (const auto &message : channel.getMessageSnapshot())
    {
        if (!message->id.isEmpty())
        {
            ids->insert(message->id);
        }
    }
    return ids;
}

}  // namespace

bool TwitchChannel::useChatArchiveForHistory() const
{
    if (!chatarchive::isEnabled() || !getSettings()->chatArchiveLoadOnConnect)
    {
        return false;
    }
    const auto info = chatarchive::channelInfo(this->getName());
    return info && info->collecting;
}

void TwitchChannel::whenArchiveChannelsKnown(std::function<void()> then)
{
    // `coverage` is what asks for the list, so it goes first
    if (!chatarchive::isEnabled() ||
        !getSettings()->chatArchiveLoadOnConnect ||
        chatarchive::coverage(this->getName()) !=
            chatarchive::Coverage::Unknown ||
        !chatarchive::channelsPending())
    {
        then();
        return;
    }

    // Right after startup the list is still on its way. It is asked for once
    // for all channels, so this is one short wait and not one per channel.
    auto done = std::make_shared<bool>(false);
    auto finish = [weak = this->weakFromThis(), done, then = std::move(then)] {
        auto self = weak.lock();
        if (!self || *done)
        {
            return;
        }
        *done = true;
        self->archiveChannelsWait_.clear();
        then();
    };
    this->archiveChannelsWait_.clear();
    this->archiveChannelsWait_.managedConnect(
        chatarchive::channelsChanged(), [finish] {
            // Not from inside the signal: finishing drops this connection
            QTimer::singleShot(0, QCoreApplication::instance(), finish);
        });
    // Loading the list failed without a word, or the archive is slow
    QTimer::singleShot(ARCHIVE_CHANNELS_WAIT_MS, QCoreApplication::instance(),
                       finish);
}

void TwitchChannel::addRecentMessages(const std::vector<MessagePtr> &history)
{
    // Messages that arrived live while the history was on its way are part of
    // the history too
    const auto loaded = loadedMessageIDs(*this);
    std::vector<MessagePtr> messages;
    messages.reserve(history.size());
    for (const auto &message : history)
    {
        if (message->id.isEmpty() || !loaded->contains(message->id))
        {
            messages.push_back(message);
        }
    }

    this->addMessagesAtStart(messages);

    std::vector<MessagePtr> msgs;
    for (const auto &msg : messages)
    {
        const auto highlighted = msg->flags.has(MessageFlag::Highlighted);
        const auto showInMentions = msg->flags.has(MessageFlag::ShowInMentions);
        const auto suppressMentions =
            msg->flags.has(MessageFlag::DoNotShowInMentions);
        if (highlighted && showInMentions && !suppressMentions)
        {
            msgs.push_back(msg);
        }
    }

    getApp()->getTwitch()->getMentionsChannel()->fillInMissingMessages(msgs);
}

void TwitchChannel::loadRecentMessages()
{
    if (!getSettings()->loadTwitchMessageHistoryOnConnect)
    {
        return;
    }

    if (this->loadingRecentMessages_.test_and_set())
    {
        return;  // already loading
    }

    this->whenArchiveChannelsKnown([this] {
        if (this->useChatArchiveForHistory())
        {
            this->loadRecentMessagesFromArchive();
        }
        else
        {
            this->loadRecentMessagesFromService();
        }
    });
}

void TwitchChannel::loadRecentMessagesFromService()
{
    auto weak = this->weakFromThis();
    recentmessages::load(
        this->getName(), weak,
        [weak](const auto &messages) {
            assert(!isAppAboutToQuit());
            auto tc = weak.lock();
            if (!tc)
            {
                return;
            }

            tc->addRecentMessages(messages);
            tc->loadingRecentMessages_.clear();
        },
        [weak]() {
            auto shared = weak.lock();
            if (!shared)
            {
                return;
            }

            shared->loadingRecentMessages_.clear();
        },
        getSettings()->twitchMessageHistoryLimit.getValue(), std::nullopt,
        std::nullopt, false);
}

void TwitchChannel::loadRecentMessagesFromArchive()
{
    // The last `twitchMessageHistoryLimit` lines or the last 15 minutes,
    // whichever is more, as far as they fit into this channel
    struct Progress {
        QStringList lines;
        size_t capacity = 0;
        qint64 floorMs = 0;
    };
    auto progress = std::make_shared<Progress>();
    const auto limit = this->messageLimit();
    const auto count = this->countMessages();
    progress->capacity = count >= limit ? 0 : limit - count;
    progress->floorMs =
        QDateTime::currentMSecsSinceEpoch() - ARCHIVE_HISTORY_SPAN_MS;

    if (progress->capacity == 0)
    {
        this->loadingRecentMessages_.clear();
        return;
    }

    auto weak = this->weakFromThis();

    auto build = [weak, progress] {
        auto self = weak.lock();
        if (!self)
        {
            return;
        }
        chatarchive::BuildOptions options;
        options.dateBefore = self->lastDate_;
        options.skipIDs = loadedMessageIDs(*self);
        chatarchive::buildMessages(
            std::move(progress->lines), weak, std::move(options),
            [weak](chatarchive::BuiltMessages built) {
                auto self = weak.lock();
                if (!self)
                {
                    return;
                }
                if (built.lastDate.isValid())
                {
                    self->lastDate_ = built.lastDate;
                }
                self->addRecentMessages(built.messages);
                self->loadingRecentMessages_.clear();
                self->earlierMessagesStateChanged.invoke();
            });
    };

    // Shared with itself, so a page can ask for the page before it
    auto request = std::make_shared<
        std::function<void(const chatarchive::IrcQuery &)>>();
    *request = [weak, progress, build,
                weakRequest = std::weak_ptr(request)](
                   const chatarchive::IrcQuery &query) {
        auto self = weak.lock();
        auto request = weakRequest.lock();
        if (!self || !request)
        {
            return;
        }
        chatarchive::fetchIrc(
            self->getName(), query, chatarchive::Priority::Background,
            [progress, build, request](chatarchive::RawPage page) {
                const auto oldestMs = page.oldestMs;
                page.lines.append(std::move(progress->lines));
                progress->lines = std::move(page.lines);

                const auto loaded =
                    static_cast<size_t>(progress->lines.size());
                if (page.hasMore && oldestMs > progress->floorMs &&
                    loaded < progress->capacity)
                {
                    chatarchive::IrcQuery next;
                    next.cursor = page.prevCursor;
                    next.afterMs = progress->floorMs;
                    next.limit = static_cast<int>(std::min<size_t>(
                        ARCHIVE_PAGE_LINES, progress->capacity - loaded));
                    (*request)(next);
                    return;
                }
                build();
            },
            [weak, progress, build](const chatarchive::Error &error) {
                auto self = weak.lock();
                if (!self)
                {
                    return;
                }
                if (!progress->lines.isEmpty())
                {
                    // Later pages failed, show what we got
                    build();
                    return;
                }
                qCDebug(chatterinoRecentMessages)
                    << "Chat archive has no history for" << self->getName()
                    << "-" << error.message;
                self->loadRecentMessagesFromService();
            });
    };

    chatarchive::IrcQuery first;
    first.limit = static_cast<int>(std::clamp<size_t>(
        static_cast<size_t>(
            std::max(1, getSettings()->twitchMessageHistoryLimit.getValue())),
        1, std::min<size_t>(ARCHIVE_PAGE_LINES, progress->capacity)));
    (*request)(first);
}

void TwitchChannel::loadRecentMessagesReconnect()
{
    if (!getSettings()->loadTwitchMessageHistoryOnConnect)
    {
        return;
    }

    if (this->loadingRecentMessages_.test_and_set())
    {
        return;  // already loading
    }

    const auto now = std::chrono::system_clock::now();
    int limit = getSettings()->twitchMessageHistoryLimit.getValue();
    if (this->lastConnectedAt_.has_value())
    {
        // calculate how many messages could have occurred
        // while we were not connected to the channel
        // assuming a maximum of 10 messages per second
        const auto secondsSinceDisconnect =
            std::chrono::duration_cast<std::chrono::seconds>(
                now - this->lastConnectedAt_.value())
                .count();
        limit =
            std::min(static_cast<int>(secondsSinceDisconnect + 1) * 10, limit);
    }

    if (!this->useChatArchiveForHistory() || !this->lastConnectedAt_)
    {
        this->loadRecentMessagesReconnectFromService(limit, now);
        return;
    }

    const auto toMs = [](std::chrono::time_point<std::chrono::system_clock> t) {
        return static_cast<qint64>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                t.time_since_epoch())
                .count());
    };
    chatarchive::IrcQuery query;
    query.limit = std::clamp(limit, 1, ARCHIVE_PAGE_LINES);
    query.afterMs = toMs(*this->lastConnectedAt_);
    query.beforeMs = toMs(now);

    auto weak = this->weakFromThis();
    chatarchive::fetchIrc(
        this->getName(), query, chatarchive::Priority::Background,
        [weak](chatarchive::RawPage page) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            chatarchive::BuildOptions options;
            options.dateBefore = self->lastDate_;
            chatarchive::buildMessages(
                std::move(page.lines), weak, std::move(options),
                [weak](chatarchive::BuiltMessages built) {
                    auto self = weak.lock();
                    if (!self)
                    {
                        return;
                    }
                    if (built.lastDate.isValid())
                    {
                        self->lastDate_ = built.lastDate;
                    }
                    self->fillInMissingMessages(built.messages);
                    self->loadingRecentMessages_.clear();
                });
        },
        [weak, limit, now](const chatarchive::Error &) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            self->loadRecentMessagesReconnectFromService(limit, now);
        });
}

void TwitchChannel::loadRecentMessagesReconnectFromService(
    int limit, std::chrono::time_point<std::chrono::system_clock> now)
{
    auto weak = this->weakFromThis();
    recentmessages::load(
        this->getName(), weak,
        [weak](const auto &messages) {
            auto shared = weak.lock();
            if (!shared)
            {
                return;
            }

            shared->fillInMissingMessages(messages);
            shared->loadingRecentMessages_.clear();
        },
        [weak]() {
            auto shared = weak.lock();
            if (!shared)
            {
                return;
            }

            shared->loadingRecentMessages_.clear();
        },
        limit, this->lastConnectedAt_, now, true);
}

chatarchive::EarlierLoader &TwitchChannel::earlierLoader()
{
    if (!this->earlierLoader_)
    {
        this->earlierLoader_ = std::make_shared<chatarchive::EarlierLoader>(
            this->weakFromThis(), this->weak_from_this());
        // The loader belongs to this channel, so the connection can't outlive
        // either of them
        std::ignore = this->earlierLoader_->stateChanged.connect([this] {
            this->earlierMessagesStateChanged.invoke();
        });
    }
    return *this->earlierLoader_;
}

void TwitchChannel::loadEarlierMessages(const chatarchive::EarlierAmount &amount)
{
    this->earlierLoader().load(amount);
}

QDateTime TwitchChannel::streamStartedAt() const
{
    const auto status = this->accessStreamStatus();
    if (!status->live || !status->startedAt.isValid())
    {
        return {};
    }
    return status->startedAt;
}

void TwitchChannel::cancelEarlierMessages()
{
    if (this->earlierLoader_)
    {
        this->earlierLoader_->cancel();
    }
}

chatarchive::EarlierState TwitchChannel::earlierMessagesState()
{
    if (!chatarchive::isEnabled() ||
        chatarchive::coverage(this->getName()) !=
            chatarchive::Coverage::Archived)
    {
        return {};
    }
    return this->earlierLoader().state();
}

void TwitchChannel::refreshPubSub()
{
    if (getApp()->isTest())
    {
        return;
    }

    auto roomId = this->roomId();
    if (roomId.isEmpty())
    {
        return;
    }

    auto currentAccount = getApp()->getAccounts()->twitch.getCurrent();

    getApp()->getTwitchPubSub()->listenToChannelPointRewards(roomId);
    getApp()->getTwitchPubSub()->listenToPinnedChatUpdates(roomId);
    getApp()->getTwitchPubSub()->listenToRaid(roomId);
    getApp()->getTwitchPubSub()->listenToChannelEvents(roomId);
    this->refreshChannelEvents();

    if (currentAccount->isAnon())
    {
        qCDebug(chatterinoTwitchEventSub)
            << "Current account is anon - drop all privileged eventsub handles"
            << this->roomId();
        this->eventSubChannelModerateHandle.reset();
        this->eventSubAutomodMessageHoldHandle.reset();
        this->eventSubAutomodMessageUpdateHandle.reset();
        this->eventSubSuspiciousUserMessageHandle.reset();
        this->eventSubSuspiciousUserUpdateHandle.reset();
        this->eventSubChannelChatUserMessageHoldHandle.reset();
        this->eventSubChannelChatUserMessageUpdateHandle.reset();
        return;
    }

    const auto &currentTwitchUserID = currentAccount->getUserId();

    if (this->hasModRights())
    {
        qCDebug(chatterinoTwitchEventSub)
            << "Current account is mod - subscribe to privileged eventsub "
               "handles"
            << this->roomId();
        this->eventSubChannelModerateHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.moderate",
                .subscriptionVersion = "2",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });
        this->eventSubAutomodMessageHoldHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "automod.message.hold",
                .subscriptionVersion = "2",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });
        this->eventSubAutomodMessageUpdateHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "automod.message.update",
                .subscriptionVersion = "2",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });
        this->eventSubSuspiciousUserMessageHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.suspicious_user.message",
                .subscriptionVersion = "1",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });
        this->eventSubSuspiciousUserUpdateHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.suspicious_user.update",
                .subscriptionVersion = "1",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });

        this->eventSubChannelChatUserMessageHoldHandle.reset();
        this->eventSubChannelChatUserMessageUpdateHandle.reset();
    }
    else
    {
        qCDebug(chatterinoTwitchEventSub)
            << "Current account is no longer a moderator - drop privileged "
               "eventsub handles"
            << this->roomId();
        this->eventSubChannelModerateHandle.reset();
        this->eventSubAutomodMessageHoldHandle.reset();
        this->eventSubAutomodMessageUpdateHandle.reset();
        this->eventSubSuspiciousUserMessageHandle.reset();
        this->eventSubSuspiciousUserUpdateHandle.reset();

        this->eventSubChannelChatUserMessageHoldHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.chat.user_message_hold",
                .subscriptionVersion = "1",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "user_id",
                            currentTwitchUserID,
                        },
                    },
            });

        this->eventSubChannelChatUserMessageUpdateHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.chat.user_message_update",
                .subscriptionVersion = "1",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "user_id",
                            currentTwitchUserID,
                        },
                    },
            });
    }
}

void TwitchChannel::refreshChatters()
{
    // helix endpoint only works for mods
    if (!this->hasModRights())
    {
        return;
    }

    // setting?
    const auto streamStatus = this->accessStreamStatus();
    const auto viewerCount = static_cast<int>(streamStatus->viewerCount);
    if (getSettings()->onlyFetchChattersForSmallerStreamers)
    {
        if (streamStatus->live &&
            viewerCount > getSettings()->smallStreamerLimit)
        {
            return;
        }
    }

    // Get chatter list via helix api
    getHelix()->getChatters(
        this->roomId(),
        getApp()->getAccounts()->twitch.getCurrent()->getUserId(),
        MAX_CHATTERS_TO_FETCH, nullptr,
        [weak = this->weakFromThis()](const auto &result) {
            if (auto shared = weak.lock())
            {
                shared->updateOnlineChatters(result.chatters);
            }
        },
        // Refresh chatters should only be used when failing silently is an option
        [](auto error, auto message) {
            (void)error;
            (void)message;
        });
}

void TwitchChannel::addReplyThread(const std::shared_ptr<MessageThread> &thread)
{
    this->threads_[thread->rootId()] = thread;
}

const std::unordered_map<QString, std::weak_ptr<MessageThread>> &
    TwitchChannel::threads() const
{
    return this->threads_;
}

std::shared_ptr<MessageThread> TwitchChannel::getOrCreateThread(
    const MessagePtr &message)
{
    assert(message != nullptr);

    auto threadIt = this->threads_.find(message->id);
    if (threadIt != this->threads_.end() && !threadIt->second.expired())
    {
        return threadIt->second.lock();
    }

    auto thread = std::make_shared<MessageThread>(message);
    this->addReplyThread(thread);
    return thread;
}

void TwitchChannel::cleanUpReplyThreads()
{
    for (auto it = this->threads_.begin(), last = this->threads_.end();
         it != last;)
    {
        bool doErase = true;
        if (auto thread = it->second.lock())
        {
            doErase = thread->liveCount() == 0;
        }

        if (doErase)
        {
            it = this->threads_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void TwitchChannel::refreshBadges()
{
    if (this->roomId().isEmpty())
    {
        return;
    }

    getHelix()->getChannelBadges(
        this->roomId(),
        // successCallback
        [weak = this->weakFromThis()](const auto &channelBadges) {
            auto shared = weak.lock();
            if (!shared)
            {
                // The channel has been closed inbetween us making the request and the request finishing
                return;
            }

            shared->addTwitchBadgeSets(channelBadges);
        },
        // failureCallback
        [weak = this->weakFromThis()](auto error, const auto &message) {
            auto shared = weak.lock();
            if (!shared)
            {
                // The channel has been closed inbetween us making the request and the request finishing
                return;
            }

            QString errorMessage("Failed to load channel badges - ");

            switch (error)
            {
                case HelixGetChannelBadgesError::Forwarded: {
                    errorMessage += message;
                }
                break;

                // This would most likely happen if the service is down, or if the JSON payload returned has changed format
                case HelixGetChannelBadgesError::Unknown: {
                    errorMessage += "An unknown error has occurred.";
                }
                break;
            }

            shared->addSystemMessage(errorMessage);
        });
}

void TwitchChannel::addTwitchBadgeSets(const HelixChannelBadges &channelBadges)
{
    auto badgeSets = this->badgeSets_.access();

    for (const auto &badgeSet : channelBadges.badgeSets)
    {
        const auto &setID = badgeSet.setID;
        for (const auto &version : badgeSet.versions)
        {
            auto emote = Emote{
                .name = EmoteName{},
                .images =
                    ImageSet{
                        Image::fromUrl(version.imageURL1x, 1, BASE_BADGE_SIZE),
                        Image::fromUrl(version.imageURL2x, .5,
                                       BASE_BADGE_SIZE * 2),
                        Image::fromUrl(version.imageURL4x, .25,
                                       BASE_BADGE_SIZE * 4),
                    },
                .tooltip = Tooltip{version.title},
                .homePage = version.clickURL,
            };
            (*badgeSets)[setID][version.id] = std::make_shared<Emote>(emote);
        }
    }
}

void TwitchChannel::refreshCheerEmotes()
{
    getHelix()->getCheermotes(
        this->roomId(),
        [weak = this->weakFromThis()](
            const std::vector<HelixCheermoteSet> &cheermoteSets) {
            auto shared = weak.lock();
            if (!shared)
            {
                return;
            }

            shared->setCheerEmoteSets(cheermoteSets);
        },
        [] {
            // Failure
        });
}

void TwitchChannel::setCheerEmoteSets(
    const std::vector<HelixCheermoteSet> &cheermoteSets)
{
    std::vector<CheerEmoteSet> emoteSets;

    for (const auto &set : cheermoteSets)
    {
        auto cheerEmoteSet = CheerEmoteSet();
        cheerEmoteSet.regex =
            QRegularExpression("^" + set.prefix + "([1-9][0-9]*)$",
                               QRegularExpression::CaseInsensitiveOption);

        for (const auto &tier : set.tiers)
        {
            CheerEmote cheerEmote;

            cheerEmote.color = QColor(tier.color);
            cheerEmote.minBits = tier.minBits;
            cheerEmote.regex = cheerEmoteSet.regex;

            // TODO(pajlada): We currently hardcode dark here :|
            // We will continue to do so for now since we haven't had to
            // solve that anywhere else

            // Combine the prefix (e.g. BibleThump) with the tier (1, 100 etc.)
            auto emoteTooltip = set.prefix + tier.id + "<br>Twitch Cheer Emote";
            auto makeImageSet = [](const HelixCheermoteImage &image) {
                return ImageSet{
                    Image::fromUrl(image.imageURL1x, 1.0, BASE_BADGE_SIZE),
                    Image::fromUrl(image.imageURL2x, 0.5, BASE_BADGE_SIZE * 2),
                    Image::fromUrl(image.imageURL4x, 0.25, BASE_BADGE_SIZE * 4),
                };
            };
            cheerEmote.animatedEmote = std::make_shared<Emote>(Emote{
                .name = EmoteName{u"cheer emote"_s},
                .images = makeImageSet(tier.darkAnimated),
                .tooltip = Tooltip{emoteTooltip},
                .homePage = Url{},
            });
            cheerEmote.staticEmote = std::make_shared<Emote>(Emote{
                .name = EmoteName{u"cheer emote"_s},
                .images = makeImageSet(tier.darkStatic),
                .tooltip = Tooltip{emoteTooltip},
                .homePage = Url{},
            });

            cheerEmoteSet.cheerEmotes.emplace_back(std::move(cheerEmote));
        }

        // Sort cheermotes by cost
        std::sort(cheerEmoteSet.cheerEmotes.begin(),
                  cheerEmoteSet.cheerEmotes.end(),
                  [](const auto &lhs, const auto &rhs) {
                      return lhs.minBits > rhs.minBits;
                  });

        emoteSets.emplace_back(std::move(cheerEmoteSet));
    }

    *this->cheerEmoteSets_.access() = std::move(emoteSets);
}

void TwitchChannel::createClip(const QString &title,
                               const std::optional<int> duration)
{
    if (!this->isLive())
    {
        this->addSystemMessage(
            "Cannot create clip while the channel is offline!");
        return;
    }

    // timer has never started, proceed and start it
    if (!this->clipCreationTimer_.isValid())
    {
        this->clipCreationTimer_.start();
    }
    else if (this->clipCreationTimer_.elapsed() < CLIP_CREATION_COOLDOWN ||
             this->isClipCreationInProgress)
    {
        return;
    }

    this->addSystemMessage("Creating clip...");
    this->isClipCreationInProgress = true;

    getHelix()->createClip(
        this->roomId(), title, duration,
        // successCallback
        [this](const HelixClip &clip) {
            MessageBuilder builder;
            QString text(
                "Clip created! Copy link to clipboard or edit it in browser.");
            builder.message().messageText = text;
            builder.message().searchText = text;
            builder.message().flags.set(MessageFlag::System);

            builder.emplace<TimestampElement>();
            // text
            builder.emplace<TextElement>("Clip created!",
                                         MessageElementFlag::Text,
                                         MessageColor::System);
            // clip link
            builder
                .emplace<TextElement>("Copy link to clipboard",
                                      MessageElementFlag::Text,
                                      MessageColor::Link)
                ->setLink(Link(Link::CopyToClipboard,
                               u"https://clips.twitch.tv/" % clip.id));
            // separator text
            builder.emplace<TextElement>("or", MessageElementFlag::Text,
                                         MessageColor::System);
            // edit link
            builder
                .emplace<TextElement>("edit it in browser.",
                                      MessageElementFlag::Text,
                                      MessageColor::Link)
                ->setLink(Link(Link::Url, clip.editUrl));

            this->addMessage(builder.release(), MessageContext::Original);
        },
        // failureCallback
        [this](auto error, auto errorMessage) {
            MessageBuilder builder;
            QString text;
            builder.message().flags.set(MessageFlag::System);

            builder.emplace<TimestampElement>();

            switch (error)
            {
                case HelixClipError::ClipsUnavailable: {
                    text = u"Failed to create a clip - clips are temporarily "
                           u"unavailable: " %
                           errorMessage;
                    builder.emplace<TextElement>(text, MessageElementFlag::Text,
                                                 MessageColor::System);
                }
                break;

                case HelixClipError::ClipsDisabled: {
                    text = "Failed to create a clip - the streamer has clips "
                           "disabled in their channel.";
                    builder.emplace<TextElement>(text, MessageElementFlag::Text,
                                                 MessageColor::System);
                }
                break;

                case HelixClipError::ClipsRestricted: {
                    text = "Failed to create a clip - the streamer has "
                           "restricted clip creation to subscribers, or "
                           "followers of an unknown duration.";
                    builder.emplace<TextElement>(text, MessageElementFlag::Text,
                                                 MessageColor::System);
                }
                break;

                case HelixClipError::ClipsRestrictedCategory: {
                    text = "Failed to create a clip - the streamer has "
                           "disabled clips while in this category.";
                    builder.emplace<TextElement>(text, MessageElementFlag::Text,
                                                 MessageColor::System);
                }
                break;

                case HelixClipError::UserNotAuthenticated: {
                    builder.emplace<TextElement>("Failed to create a clip - "
                                                 "you need to re-authenticate.",
                                                 MessageElementFlag::Text,
                                                 MessageColor::System);
                    builder
                        .emplace<TextElement>(
                            "Click here to add your account again.",
                            MessageElementFlag::Text, MessageColor::Link)
                        ->setLink({Link::OpenAccountsPage, QString()});
                    text = "Failed to create a clip - you need to "
                           "re-authenticate. Click here to add your account "
                           "again.";
                }
                break;

                // This would most likely happen if the service is down, or if the JSON payload returned has changed format
                case HelixClipError::Unknown:
                default: {
                    text = u"Failed to create a clip: " % errorMessage;
                    builder.emplace<TextElement>(text, MessageElementFlag::Text,
                                                 MessageColor::System);
                }
                break;
            }

            builder.message().messageText = text;
            builder.message().searchText = text;

            this->addMessage(builder.release(), MessageContext::Original);
        },
        // finallyCallback - this will always execute, so clip creation won't ever be stuck
        [this] {
            this->clipCreationTimer_.restart();
            this->isClipCreationInProgress = false;
        });
}

void TwitchChannel::deleteMessagesAs(const QString &messageID,
                                     TwitchAccount *moderator)
{
    getHelix()->deleteChatMessages(
        this->roomId(), moderator->getUserId(), messageID,
        []() {
            // Success handling, we do nothing: IRC/pubsub will dispatch the correct
            // events to update state for us.
        },
        [lifetime{this->weakFromThis()}, messageID](auto error,
                                                    const auto &message) {
            auto self = lifetime.lock();
            if (!self)
            {
                return;
            }

            QString errorMessage = QString("Failed to delete chat messages - ");

            switch (error)
            {
                case HelixDeleteChatMessagesError::UserMissingScope: {
                    errorMessage +=
                        "Missing required scope. Re-login with your "
                        "account and try again.";
                }
                break;

                case HelixDeleteChatMessagesError::UserNotAuthorized: {
                    errorMessage +=
                        "you don't have permission to perform that action.";
                }
                break;

                case HelixDeleteChatMessagesError::MessageUnavailable: {
                    // Override default message prefix to match with IRC message format
                    errorMessage =
                        QString("The message %1 does not exist, was deleted, "
                                "or is too old to be deleted.")
                            .arg(messageID);
                }
                break;

                case HelixDeleteChatMessagesError::UserNotAuthenticated: {
                    errorMessage += "you need to re-authenticate.";
                }
                break;

                case HelixDeleteChatMessagesError::Forwarded: {
                    errorMessage += message;
                }
                break;

                case HelixDeleteChatMessagesError::Unknown:
                default: {
                    errorMessage += "An unknown error has occurred.";
                }
                break;
            }

            self->addSystemMessage(errorMessage);
        });
}

void TwitchChannel::pinMessageAs(const QString &messageID,
                                 std::optional<std::chrono::seconds> duration,
                                 const TwitchAccount &moderator,
                                 QString textHint)
{
    this->pinOrUpdateMessage(false, messageID, duration, moderator,
                             std::move(textHint));
}

void TwitchChannel::updatePinnedMessageAs(
    const QString &messageID, std::optional<std::chrono::seconds> duration,
    const TwitchAccount &moderator, QString textHint)
{
    this->pinOrUpdateMessage(true, messageID, duration, moderator,
                             std::move(textHint));
}

void TwitchChannel::pinOrUpdateMessage(
    bool update, const QString &messageID,
    std::optional<std::chrono::seconds> duration,
    const TwitchAccount &moderator, QString textHint)
{
    auto onSuccess = [weak = this->weakFromThis(), id = messageID,
                      textHint = std::move(textHint)]() {
        auto self = weak.lock();
        if (!self)
        {
            return;
        }

        self->addMessage(MessageBuilder::makePinSuccessMessage(textHint, id),
                         MessageContext::Original);
    };
    auto onError = [weak = this->weakFromThis(), id = messageID](
                       HelixPinMessageError error, auto message) {
        auto chan = weak.lock();
        if (!chan)
        {
            return;
        }

        if (message.isEmpty())
        {
            message = "(empty message)";
        }

        using Error = HelixPinMessageError;

        auto errorMessage = [&]() -> QString {
            switch (error)
            {
                case Error::InvalidParameter:
                    return "Failed to pin message: " + message;
                case Error::MissingScope:
                    return "Missing required scope. Re-login with your "
                           "account and try again.";
                case Error::Forbidden:
                    return "You are not allowed to pin messages in this "
                           "channel.";
                case Error::NotFound:
                    return "Failed to find message with id \"" % id % "\".";
                case Error::AlreadyPinned:
                    return "The message is already pinned.";

                case Error::Forwarded:
                    return message;
                case Error::Unknown:
                default:
                    return "Unknown error: " + message;
            }
        }();
        chan->addSystemMessage(errorMessage);
    };

    if (update)
    {
        getHelix()->updatePinnedChatMessage(
            this->roomId(), moderator.getUserId(), messageID, duration,
            std::move(onSuccess), std::move(onError));
    }
    else
    {
        getHelix()->pinChatMessage(this->roomId(), moderator.getUserId(),
                                   messageID, duration, std::move(onSuccess),
                                   std::move(onError));
    }
}

void TwitchChannel::unpinMessageAs(const QString &messageID,
                                   const TwitchAccount &moderator)
{
    getHelix()->unpinChatMessage(
        this->roomId(), moderator.getUserId(), messageID,
        [weak = this->weakFromThis()] {
            auto chan = weak.lock();
            if (!chan)
            {
                return;
            }

            chan->addSystemMessage("Unpinned message.");
        },
        [weak = this->weakFromThis(), messageID](HelixUnpinMessageError error,
                                                 auto message) {
            auto chan = weak.lock();
            if (!chan)
            {
                return;
            }

            if (message.isEmpty())
            {
                message = "(empty message)";
            }

            using Error = HelixUnpinMessageError;

            auto errorMessage = [&]() -> QString {
                switch (error)
                {
                    case Error::MissingScope:
                        return "Missing required scope. Re-login with your "
                               "account and try again.";
                    case Error::Forbidden:
                        return "You are not allowed to unpin messages in this "
                               "channel.";
                    case Error::NotFound:
                        return "Failed to find message with id \"" % messageID %
                               "\".";

                    case Error::Forwarded:
                        return message;
                    case Error::Unknown:
                    default:
                        return "Unknown error: " + message;
                }
            }();
            chan->addSystemMessage(errorMessage);
        });
}

std::optional<EmotePtr> TwitchChannel::twitchBadge(const QString &set,
                                                   const QString &version) const
{
    auto badgeSets = this->badgeSets_.access();
    auto it = badgeSets->find(set);
    if (it != badgeSets->end())
    {
        auto it2 = it->second.find(version);
        if (it2 != it->second.end())
        {
            return it2->second;
        }
    }
    return std::nullopt;
}

std::vector<FfzBadges::Badge> TwitchChannel::ffzChannelBadges(
    const QString &userID) const
{
    this->tgFfzChannelBadges_.guard();

    auto it = this->ffzChannelBadges_.find(userID);
    if (it == this->ffzChannelBadges_.end())
    {
        return {};
    }

    std::vector<FfzBadges::Badge> badges;

    const auto *ffzBadges = getApp()->getFfzBadges();

    for (const auto &badgeID : it->second)
    {
        auto badge = ffzBadges->getBadge(badgeID);
        if (badge.has_value())
        {
            badges.emplace_back(*badge);
        }
    }

    return badges;
}

void TwitchChannel::setFfzChannelBadges(FfzChannelBadgeMap map)
{
    this->tgFfzChannelBadges_.guard();
    this->ffzChannelBadges_ = std::move(map);
}

std::optional<EmotePtr> TwitchChannel::ffzCustomModBadge() const
{
    return this->ffzCustomModBadge_.get();
}

std::optional<EmotePtr> TwitchChannel::ffzCustomVipBadge() const
{
    return this->ffzCustomVipBadge_.get();
}

void TwitchChannel::setFfzCustomModBadge(std::optional<EmotePtr> badge)
{
    this->ffzCustomModBadge_.set(std::move(badge));
}

void TwitchChannel::setFfzCustomVipBadge(std::optional<EmotePtr> badge)
{
    this->ffzCustomVipBadge_.set(std::move(badge));
}

std::optional<CheerEmote> TwitchChannel::cheerEmote(const QString &string) const
{
    auto sets = this->cheerEmoteSets_.access();
    for (const auto &set : *sets)
    {
        auto match = set.regex.match(string);
        if (!match.hasMatch())
        {
            continue;
        }
        QString amount = match.captured(1);
        bool ok = false;
        int bitAmount = amount.toInt(&ok);
        if (!ok)
        {
            qCDebug(chatterinoTwitch)
                << "Error parsing bit amount in cheerEmote";
        }
        for (const auto &emote : set.cheerEmotes)
        {
            if (bitAmount >= emote.minBits)
            {
                return emote;
            }
        }
    }
    return std::nullopt;
}

void TwitchChannel::updateBttvActivity()
{
    if (!getApp()->getBttvLiveUpdates())
    {
        return;
    }

    auto now = QDateTime::currentDateTimeUtc();
    if (this->nextBttvActivity_.isValid() && now < this->nextBttvActivity_)
    {
        return;
    }
    this->nextBttvActivity_ = now.addSecs(60);

    qCDebug(chatterinoBttv) << "Sending activity in" << this->getName();

    auto acc = getApp()->getAccounts()->twitch.getCurrent();
    if (acc->isAnon())
    {
        return;
    }
    getApp()->getBttvLiveUpdates()->broadcastMe(this->roomId(),
                                                acc->getUserId());
}

void TwitchChannel::updateSevenTVActivity()
{
    static const QString seventvActivityUrl =
        QStringLiteral("https://7tv.io/v3/users/%1/presences");

    const auto currentSeventvUserID =
        getApp()->getAccounts()->twitch.getCurrent()->getSeventvUserID();
    if (currentSeventvUserID.isEmpty())
    {
        return;
    }

    if (!getSettings()->enableSevenTVEventAPI ||
        !getSettings()->sendSevenTVActivity)
    {
        return;
    }

    if (this->nextSeventvActivity_.isValid() &&
        QDateTime::currentDateTimeUtc() < this->nextSeventvActivity_)
    {
        return;
    }
    // Make sure to not send activity again before receiving the response
    this->nextSeventvActivity_ = this->nextSeventvActivity_.addSecs(300);

    qCDebug(chatterinoSeventv) << "Sending activity in" << this->getName();

    getApp()->getSeventvAPI()->updatePresence(
        this->roomId(), currentSeventvUserID,
        [chan = this->weakFromThis()]() {
            const auto self = chan.lock();
            if (!self)
            {
                return;
            }
            self->nextSeventvActivity_ =
                QDateTime::currentDateTimeUtc().addSecs(60);
        },
        [](const auto &result) {
            qCDebug(chatterinoSeventv)
                << "Failed to update 7TV activity:" << result.formatError();
        });
}

void TwitchChannel::listenSevenTVCosmetics() const
{
    if (getApp()->getSeventvEventAPI())
    {
        getApp()->getSeventvEventAPI()->subscribeTwitchChannel(this->roomId());
    }
}

void TwitchChannel::syncSendWaitTimer()
{
    auto now = std::chrono::steady_clock::now();
    const auto remaining =
        this->sendWaitEnd_.has_value()
            ? std::chrono::duration_cast<std::chrono::seconds>(
                  this->sendWaitEnd_.value() - now)
            : 0s;
    if (remaining <= 0s)
    {
        this->sendWaitTimer_.stop();
        this->sendWaitUpdate.invoke("");
    }
    else
    {
        this->sendWaitUpdate.invoke(formatTime(remaining, 2));
    }
}

void TwitchChannel::setSendWait(int seconds)
{
    if (seconds <= 0)
    {
        if (this->sendWaitEnd_.has_value())
        {
            this->sendWaitEnd_ = std::nullopt;
            this->syncSendWaitTimer();
        }
        return;
    }
    this->sendWaitEnd_ =
        std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    if (!this->sendWaitTimer_.isActive())
    {
        this->sendWaitTimer_.start(1s);
        this->syncSendWaitTimer();
    }
}

bool TwitchChannel::isLoadingRecentMessages() const
{
    return this->loadingRecentMessages_.test();
}

const std::vector<HelixMinimalUser> &
    TwitchChannel::getSharedChatSessionParticipants() const
{
    return this->sharedChatSessionParticipants_;
}

void TwitchChannel::probeSharedChatSession()
{
    auto now = QDateTime::currentDateTime();

    if (!this->nextSharedChatSessionUpdateTimer_.isActive() &&
        now >= this->nextSharedChatSessionProbe_)
    {
        this->nextSharedChatSessionProbe_ = now.addSecs(30);
        this->refreshSharedChatSessionState();
    }
}

void TwitchChannel::refreshSharedChatSessionState()
{
    getHelix()->getSharedChatSession(
        this->roomId(),
        [this,
         weak = this->weakFromThis()](const HelixSharedChatSession &session) {
            const auto self = weak.lock();
            if (!self)
            {
                return;
            }

            auto intervalSecs = std::clamp(
                getSettings()->sharedChatSessionRefreshInterval.getValue(), 5,
                999);
            this->nextSharedChatSessionUpdateTimer_.setInterval(intervalSecs *
                                                                1000);

            if (session.participantIds.empty())
            {
                // Allow immediate re-probe
                this->nextSharedChatSessionProbe_ =
                    QDateTime::currentDateTime();
                this->nextSharedChatSessionUpdateTimer_.stop();

                this->sharedChatSessionParticipants_.clear();
                this->sharedChatSessionParticipantIds_.clear();

                this->sharedChatStatusChanged.invoke({});

                return;
            }

            bool participantsDiffer =
                session.participantIds.size() - 1 !=
                this->sharedChatSessionParticipantIds_.size();
            if (!participantsDiffer)
            {
                for (const auto &broadcasterID : session.participantIds)
                {
                    if (this->roomId() == broadcasterID)
                    {
                        continue;
                    }

                    if (!this->sharedChatSessionParticipantIds_.contains(
                            broadcasterID))
                    {
                        participantsDiffer = true;
                        break;
                    }
                }
            }

            if (!participantsDiffer)
            {
                return;
            }

            getHelix()->fetchUsers(
                session.participantIds, {},
                [this, weak = this->weakFromThis()](const auto &users) {
                    const auto self = weak.lock();
                    if (!self)
                    {
                        return;
                    }

                    this->sharedChatSessionParticipants_.clear();
                    this->sharedChatSessionParticipantIds_.clear();

                    for (const auto &user : users)
                    {
                        if (user.id != this->roomId())
                        {
                            this->sharedChatSessionParticipantIds_.insert(
                                user.id);
                            this->sharedChatSessionParticipants_.push_back(
                                {user.id, user.login, user.displayName});
                        }
                    }

                    this->nextSharedChatSessionUpdateTimer_.start();

                    this->sharedChatStatusChanged.invoke(
                        this->sharedChatSessionParticipants_);
                },
                [] {
                    qCWarning(chatterinoTwitch) << "Failed to get user info";
                });
        },
        [](HelixGetSharedChatSessionError error, const QString &message) {
            QString errorMessage = "Failed to get shared chat session state: ";

            switch (error)
            {
                case HelixGetSharedChatSessionError::InvalidBroadcasterId: {
                    errorMessage += "Invalid broadcaster ID";
                }
                break;

                case HelixGetSharedChatSessionError::UserMissingScope: {
                    errorMessage +=
                        "Missing required scope. Re-login with your "
                        "account and try again.";
                }
                break;

                case HelixGetSharedChatSessionError::UserNotAuthorized: {
                    errorMessage +=
                        "you don't have permission to perform that action.";
                }
                break;

                case HelixGetSharedChatSessionError::Unknown: {
                    errorMessage += "Unknown error";
                }
                break;

                case HelixGetSharedChatSessionError::Forwarded: {
                    errorMessage += message;
                }
                break;
            }

            qCWarning(chatterinoTwitch) << errorMessage;
        });
}

void TwitchChannel::refreshPinnedMessage()
{
    const auto requestId = ++this->pinnedMessageRequestId_;

    // Helix's chat/pins answers only the broadcaster and mods (403 for anyone
    // else), so everyone else gets the pin the way the website does.
    auto currentAccount = getApp()->getAccounts()->twitch.getCurrent();
    if (!currentAccount || currentAccount->isAnon() || !this->hasModRights())
    {
        this->fetchPinnedMessageFromGql(requestId);
        return;
    }

    getHelix()->getPinnedChatMessage(
        this->roomId(), currentAccount->getUserId(),
        [weak = this->weakFromThis(),
         requestId](std::optional<HelixPinnedChatMessage> msg) {
            auto self = weak.lock();
            if (!self || self->pinnedMessageRequestId_ != requestId)
            {
                return;
            }
            if (msg)
            {
                self->pinnedMessage_ =
                    std::make_unique<const HelixPinnedChatMessage>(
                        std::move(*msg));
            }
            else
            {
                self->pinnedMessage_ = nullptr;
            }
            self->pinnedMessageChanged.invoke();
        },
        [weak = this->weakFromThis(), requestId](const QString &error) {
            qCWarning(chatterinoTwitch)
                << "Failed to fetch pinned message:" << error;
            auto self = weak.lock();
            if (self && self->pinnedMessageRequestId_ == requestId)
            {
                self->fetchPinnedMessageFromGql(requestId);
            }
        });
}

void TwitchChannel::fetchPinnedMessageFromGql(uint64_t requestId)
{
    if (getApp()->isTest() || this->getName().isEmpty())
    {
        return;
    }

    NetworkRequest(channelpoints::GQL_URL, NetworkRequestType::Post)
        .header("Client-Id", channelpoints::WEB_CLIENT_ID)
        .json(channelevents::buildPinnedMessageRequest(this->getName()))
        .timeout(15000)
        .onSuccess([weak = this->weakFromThis(),
                    requestId](const NetworkResult &result) {
            auto self = weak.lock();
            if (!self || self->pinnedMessageRequestId_ != requestId)
            {
                return;
            }
            QString error;
            auto msg = channelevents::parsePinnedMessage(
                result.parseJson(), QDateTime::currentDateTimeUtc(), error);
            if (!error.isEmpty())
            {
                qCWarning(chatterinoTwitch)
                    << "Failed to fetch pinned message of" << self->getName()
                    << "from GQL:" << error;
                return;
            }
            if (msg)
            {
                self->pinnedMessage_ =
                    std::make_unique<const HelixPinnedChatMessage>(
                        std::move(*msg));
            }
            else
            {
                self->pinnedMessage_ = nullptr;
            }
            self->pinnedMessageChanged.invoke();
        })
        .onError([weak = this->weakFromThis()](const NetworkResult &result) {
            if (auto self = weak.lock())
            {
                qCWarning(chatterinoTwitch)
                    << "Failed to fetch pinned message of" << self->getName()
                    << "from GQL:" << result.formatError();
            }
        })
        .execute();
}

const HelixPinnedChatMessage *TwitchChannel::getPinnedMessage() const
{
    return this->pinnedMessage_.get();
}

void TwitchChannel::clearPinnedMessage()
{
    if (!this->pinnedMessage_)
    {
        return;
    }
    this->pinnedMessage_.reset();
    this->pinnedMessageChanged.invoke();
}

void TwitchChannel::unpinCurrentMessage()
{
    if (!this->pinnedMessage_)
    {
        return;
    }

    auto currentAccount = getApp()->getAccounts()->twitch.getCurrent();
    if (!currentAccount || currentAccount->isAnon())
    {
        return;
    }

    const auto msgId = this->pinnedMessage_->messageID;
    getHelix()->unpinChatMessage(
        this->roomId(), currentAccount->getUserId(), msgId,
        [weak = this->weakFromThis()] {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            self->pinnedMessage_.reset();
            self->pinnedMessageChanged.invoke();
        },
        [](HelixUnpinMessageError /*error*/, const QString &message) {
            qCWarning(chatterinoTwitch)
                << "Failed to unpin message:" << message;
        });
}

void TwitchChannel::handleRaidUpdate(const RaidInfo &info)
{
    const bool isNewRaid =
        !this->raidState_ || this->raidState_->info.id != info.id;

    if (isNewRaid)
    {
        // Twitch can keep sending updates after go/cancel for the same raid.
        if (!info.id.isEmpty() && info.id == this->lastTerminalRaidId_)
        {
            return;
        }

        this->raidState_ = std::make_unique<RaidState>();
        this->announcedRaidGo_ = false;
        this->announcedRaidCancel_ = false;
    }

    const auto startedAt = this->raidState_->lastUpdateAt;
    const int existingForce = this->raidState_->info.forceRaidNowSeconds;
    this->raidState_->info = info;
    this->raidState_->phase = RaidPhase::Active;
    // Twitch repeats raid_update_v2 with a fixed force_raid_now_seconds
    // (usually 90). Keep the first timestamp so the banner can count down.
    if (startedAt.isValid())
    {
        this->raidState_->lastUpdateAt = startedAt;
        if (existingForce > 0)
        {
            this->raidState_->info.forceRaidNowSeconds = existingForce;
        }
    }
    else
    {
        this->raidState_->lastUpdateAt = QDateTime::currentDateTimeUtc();
    }

    if (isNewRaid && !this->raidState_->announcedStart)
    {
        this->raidState_->announcedStart = true;
        this->addMessage(MessageBuilder::makeRaidStartedMessage(
                             this->getDisplayName(), this->getName(),
                             info.targetName(), info.targetLogin),
                         MessageContext::Original);
        this->refreshRaidTargetStream();
    }

    this->raidChanged.invoke();
}

void TwitchChannel::handleRaidGo(const RaidInfo &info)
{
    if (this->announcedRaidGo_ || this->announcedRaidCancel_)
    {
        return;
    }

    this->announcedRaidGo_ = true;

    if (!this->raidState_)
    {
        this->raidState_ = std::make_unique<RaidState>();
    }
    if (!info.id.isEmpty())
    {
        this->raidState_->info = info;
    }
    this->raidState_->phase = RaidPhase::GoneThrough;
    if (!this->raidState_->info.id.isEmpty())
    {
        this->lastTerminalRaidId_ = this->raidState_->info.id;
    }

    this->addMessage(MessageBuilder::makeRaidGoneThroughMessage(
                         this->raidState_->info.targetName(),
                         this->raidState_->info.targetLogin),
                     MessageContext::Original);
    this->raidChanged.invoke();
    this->raidState_.reset();
}

void TwitchChannel::handleRaidCancel(const RaidInfo &info)
{
    if (this->announcedRaidGo_ || this->announcedRaidCancel_)
    {
        return;
    }

    this->announcedRaidCancel_ = true;

    if (!this->raidState_)
    {
        this->raidState_ = std::make_unique<RaidState>();
    }
    if (!info.id.isEmpty())
    {
        this->raidState_->info = info;
    }
    this->raidState_->phase = RaidPhase::Cancelled;
    if (!this->raidState_->info.id.isEmpty())
    {
        this->lastTerminalRaidId_ = this->raidState_->info.id;
    }

    this->addMessage(MessageBuilder::makeRaidCancelledMessage(
                         this->raidState_->info.targetName(),
                         this->raidState_->info.targetLogin),
                     MessageContext::Original);
    this->raidChanged.invoke();
    this->raidState_.reset();
}

const RaidState *TwitchChannel::getRaidState() const
{
    return this->raidState_.get();
}

bool TwitchChannel::tryConsumeRaidAutoFollow()
{
    if (!this->raidState_ || this->raidState_->autoFollowConsumed)
    {
        return false;
    }

    this->raidState_->autoFollowConsumed = true;
    return true;
}

void TwitchChannel::refreshRaidTargetStream()
{
    if (!this->raidState_ || this->raidState_->info.targetLogin.isEmpty())
    {
        return;
    }

    const auto raidId = this->raidState_->info.id;
    const auto login = this->raidState_->info.targetLogin;

    getHelix()->getStreamByName(
        login,
        [weak = this->weakFromThis(), raidId](bool live,
                                              const HelixStream &stream) {
            auto self = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!self || !self->raidState_ ||
                self->raidState_->info.id != raidId)
            {
                return;
            }

            self->raidState_->streamInfoFetched = true;
            self->raidState_->live = live;
            if (live)
            {
                self->raidState_->streamTitle = stream.title;
                self->raidState_->gameName = stream.gameName;
                self->raidState_->streamViewerCount = stream.viewerCount;
            }
            else
            {
                self->raidState_->streamTitle.clear();
                self->raidState_->gameName.clear();
                self->raidState_->streamViewerCount = 0;
            }
            self->raidChanged.invoke();
        },
        [weak = this->weakFromThis(), raidId] {
            auto self = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!self || !self->raidState_ ||
                self->raidState_->info.id != raidId)
            {
                return;
            }

            self->raidState_->streamInfoFetched = true;
            self->raidChanged.invoke();
        },
        [] {
        });
}

void TwitchChannel::handleHypeTrainMessage(const QString &type,
                                           const QJsonObject &data)
{
    this->applyChannelEventsResult(this->channelEvents_.applyHypeTrainMessage(
        type, data, QDateTime::currentDateTimeUtc()));
}

void TwitchChannel::handlePollMessage(const QString &type,
                                      const QJsonObject &data)
{
    this->applyChannelEventsResult(this->channelEvents_.applyPollMessage(
        type, data, QDateTime::currentDateTimeUtc()));
}

void TwitchChannel::handlePredictionMessage(const QString &type,
                                            const QJsonObject &data)
{
    this->applyChannelEventsResult(this->channelEvents_.applyPredictionMessage(
        type, data, QDateTime::currentDateTimeUtc()));
}

void TwitchChannel::refreshChannelEvents()
{
    // Requests are spaced out, a burst of updates for a train we don't know
    // only needs one snapshot.
    static constexpr qint64 MIN_GAP_MS = 5000;

    if (getApp()->isTest() || this->getName().isEmpty())
    {
        return;
    }

    const auto now = QDateTime::currentDateTimeUtc();
    const auto sinceLast = this->lastChannelEventsRequest_.isValid()
                               ? this->lastChannelEventsRequest_.msecsTo(now)
                               : MIN_GAP_MS;
    if (this->channelEventsRequestPending_ || sinceLast < MIN_GAP_MS)
    {
        if (!this->channelEventsRefreshQueued_)
        {
            this->channelEventsRefreshQueued_ = true;
            const auto delay = std::max<qint64>(1000, MIN_GAP_MS - sinceLast);
            QTimer::singleShot(delay, [weak = this->weakFromThis()] {
                if (auto self = weak.lock())
                {
                    self->channelEventsRefreshQueued_ = false;
                    self->refreshChannelEvents();
                }
            });
        }
        return;
    }

    this->channelEventsRequestPending_ = true;
    this->lastChannelEventsRequest_ = now;

    NetworkRequest(channelpoints::GQL_URL, NetworkRequestType::Post)
        .header("Client-Id", channelpoints::WEB_CLIENT_ID)
        .json(channelevents::buildSnapshotRequest(this->getName()))
        .timeout(15000)
        .onSuccess([weak = this->weakFromThis()](const NetworkResult &result) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            self->channelEventsRequestPending_ = false;

            const auto now = QDateTime::currentDateTimeUtc();
            QString error;
            auto snapshot =
                channelevents::parseSnapshot(result.parseJson(), now, error);
            if (!snapshot)
            {
                qCDebug(chatterinoTwitch)
                    << "Loading hype train/poll/prediction of"
                    << self->getName() << "failed:" << error;
                return;
            }
            self->applyChannelEventsResult(
                self->channelEvents_.applySnapshot(*snapshot, now));
        })
        .onError([weak = this->weakFromThis()](const NetworkResult &result) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            self->channelEventsRequestPending_ = false;
            qCDebug(chatterinoTwitch)
                << "Loading hype train/poll/prediction of" << self->getName()
                << "failed:" << result.formatError();
        })
        .execute();
}

void TwitchChannel::expireChannelEvents()
{
    if (this->channelEvents_.expire(QDateTime::currentDateTimeUtc()))
    {
        this->channelEventsChanged.invoke();
    }
}

const ChannelEventsTracker &TwitchChannel::channelEvents() const
{
    return this->channelEvents_;
}

void TwitchChannel::recordPollVote(const QString &pollId,
                                   const QString &choiceId)
{
    this->channelEvents_.recordPollVote(pollId, choiceId);
    this->channelEventsChanged.invoke();
}

void TwitchChannel::recordPrediction(const QString &eventId,
                                     const QString &outcomeId,
                                     std::int64_t points)
{
    this->channelEvents_.recordPrediction(eventId, outcomeId, points);
    this->channelEventsChanged.invoke();
}

void TwitchChannel::applyChannelEventsResult(
    const ChannelEventsTracker::Result &result)
{
    const auto post = [this](const QString &text) {
        MessageBuilder builder(systemMessage, text);
        builder.message().flags.set(MessageFlag::DoNotTriggerNotification);
        this->addMessage(builder.release(), MessageContext::Original);
    };

    if (result.endedHypeTrain)
    {
        post(channelevents::formatHypeTrainEnd(*result.endedHypeTrain));
    }
    if (result.endedPoll)
    {
        post(channelevents::formatPollEnd(
            *result.endedPoll,
            this->channelEvents_.pollVotes(result.endedPoll->id)));
    }
    if (result.endedPrediction)
    {
        post(channelevents::formatPredictionEnd(
            *result.endedPrediction,
            this->channelEvents_.ownPrediction(result.endedPrediction->id)));
    }

    if (result.needsSnapshot)
    {
        this->refreshChannelEvents();
    }
    if (result.changed)
    {
        this->channelEventsChanged.invoke();
    }
}

}  // namespace chatterino
