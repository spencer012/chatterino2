// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/Channel.hpp"

#include "Application.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageSimilarity.hpp"
#include "singletons/Logging.hpp"
#include "singletons/Settings.hpp"
#include "util/ChannelHelpers.hpp"

#include <algorithm>
#include <cassert>
#include <ranges>

namespace {

constexpr uint8_t MAX_RECURSION = 64;

struct RecursionGuard {
    constexpr RecursionGuard(uint8_t *count) noexcept
        : count(count)
    {
        assert(*count < MAX_RECURSION);
        *this->count += 1;
    }
    RecursionGuard(const RecursionGuard &) = delete;
    RecursionGuard(RecursionGuard &&) = delete;
    RecursionGuard &operator=(const RecursionGuard &) = delete;
    RecursionGuard &operator=(RecursionGuard &&) = delete;
    constexpr ~RecursionGuard()
    {
        *this->count -= 1;
    }

    uint8_t *count;
};

using namespace chatterino;

/// Histories shorter than this are scanned. That's cheaper than maintaining a
/// hash table.
constexpr size_t INDEX_MESSAGE_COUNT = 10000;

/// Tag for messages that may be about any user, not just their sender
constexpr uint32_t ANY_USER_TAG = 0;

/// Case insensitive hash of a login name, never ANY_USER_TAG
uint32_t loginTag(QStringView login)
{
    uint32_t hash = 2166136261U;
    for (const auto c : login)
    {
        hash = (hash ^ c.toCaseFolded().unicode()) * 16777619U;
    }
    return hash == ANY_USER_TAG ? 1 : hash;
}

uint32_t userTag(const Message &message)
{
    // Moderation messages name their target. Some subscription messages only
    // have the user in their text.
    if (!message.targetUser.isEmpty() ||
        (message.loginName.isEmpty() &&
         message.flags.has(MessageFlag::Subscription)))
    {
        return ANY_USER_TAG;
    }
    return loginTag(message.loginName);
}

}  // namespace

namespace chatterino {

//
// Channel
//
Channel::Channel(const QString &name, Type type,
                 std::optional<size_t> messageLimit)
    : completionModel(new TabCompletionModel(*this, nullptr))
    , lastDate_(QDate::currentDate())
    , name_(name)
    , messages_(messageLimit.value_or(getSettings()->channelScrollbackLimit(
          type == Type::Twitch ? name : QString{})))
    , type_(type)
{
    if (this->isTwitchChannel())
    {
        this->platform_ = "twitch";
    }
    if (!messageLimit)
    {
        auto refreshLimit = [this] {
            this->setMessageLimit(getSettings()->channelScrollbackLimit(
                this->type_ == Type::Twitch ? this->name_ : QString{}));
        };
        getSettings()->scrollbackSplitLimit.connect(
            refreshLimit, this->historySettingsConnections_, false);
        getSettings()->channelScrollbackOverrides.connect(
            refreshLimit, this->historySettingsConnections_, false);
    }
}

Channel::~Channel()
{
    auto *app = tryGetApp();
    if (app && !isAppAboutToQuit() && this->anythingLogged_)
    {
        app->getChatLogger()->closeChannel(this->name_, this->platform_);
    }
}

Channel::Type Channel::getType() const
{
    return this->type_;
}

const QString &Channel::getName() const
{
    return this->name_;
}

const QString &Channel::getDisplayName() const
{
    return this->getName();
}

const QString &Channel::getLocalizedName() const
{
    return this->getName();
}

bool Channel::isTwitchChannel() const
{
    return this->type_ >= Type::Twitch && this->type_ < Type::TwitchEnd;
}

bool Channel::isEmpty() const
{
    return this->name_.isEmpty();
}

bool Channel::hasMessages() const
{
    return !this->messages_.empty();
}

size_t Channel::countMessages() const
{
    return this->messages_.size();
}

size_t Channel::messageLimit() const
{
    return this->messages_.limit();
}

size_t Channel::messageIDIndexSize() const
{
    return this->messageIDIndex_.size();
}

void Channel::setMessageLimit(size_t limit)
{
    if (this->messageLimit() == limit)
    {
        return;
    }
    auto removed = this->messages_.setLimit(limit);
    if (this->userTagsValid_)
    {
        this->userTags_.erase_begin(removed.size());
        this->userTags_.set_capacity(this->messageLimit());
    }
    for (const auto &message : removed)
    {
        this->unindexMessageID(message);
        this->messageRemovedFromStart(message);
    }
    this->messageLimitChanged.invoke(this->messageLimit());
}

std::vector<MessagePtr> Channel::getMessageSnapshot() const
{
    return this->messages_.getSnapshot();
}

std::vector<MessagePtr> Channel::getMessageSnapshot(size_t nItems) const
{
    return this->messages_.lastN(nItems);
}

std::vector<MessagePtrMut> Channel::getMessageSnapshotMut(size_t nItems) const
{
    return this->messages_.lastNBy<MessagePtrMut>(nItems, [](const auto &msg) {
        return std::const_pointer_cast<Message>(msg);
    });
}

std::vector<MessagePtr> Channel::getOldestMessages(size_t nItems) const
{
    std::vector<MessagePtr> messages;
    for (size_t i = 0; i < nItems; ++i)
    {
        auto message = this->messages_.get(i);
        if (!message)
        {
            break;
        }
        messages.push_back(std::move(*message));
    }
    return messages;
}

MessagePtr Channel::getLastMessage() const
{
    auto last = this->messages_.last();
    if (last)
    {
        return *std::move(last);
    }
    return nullptr;
}

void Channel::addMessage(MessagePtr message, MessageContext context,
                         std::optional<MessageFlags> overridingFlags)
{
    RecursionGuard g{&this->recursionCount_};
    if (!this->canRecurse())
    {
        return;
    }

    message->freeze();

    MessagePtr deleted;

    if (context == MessageContext::Original && this->getType() != Type::None)
    {
        // Only log original messages
        auto isDoNotLogSet =
            (overridingFlags && overridingFlags->has(MessageFlag::DoNotLog)) ||
            message->flags.has(MessageFlag::DoNotLog);

        if (!isDoNotLogSet)
        {
            // Only log messages where the `DoNotLog` flag is not set
            getApp()->getChatLogger()->addMessage(this->name_, message,
                                                  this->platform_,
                                                  this->getCurrentStreamID());
            this->anythingLogged_ = true;
        }
    }

    if (this->messages_.pushBack(message, deleted))
    {
        this->unindexMessageID(deleted);
        this->messageRemovedFromStart(deleted);
    }

    if (this->messageIDIndexValid_ && !message->id.isEmpty())
    {
        this->messageIDIndex_[message->id] = message;
    }
    if (this->userTagsValid_)
    {
        // This evicts the oldest tag if a message was evicted
        this->userTags_.push_back(userTag(*message));
    }
    this->messagesAdded({&message, 1});

    this->messageAppended.invoke(message, overridingFlags);
}

void Channel::addSystemMessage(const QString &contents)
{
    auto msg = makeSystemMessage(contents);
    this->addMessage(msg, MessageContext::Original);
}

void Channel::addSystemMessage(const QString &contents,
                               const QString &targetUser)
{
    MessageBuilder builder(systemMessage, contents);
    builder->targetUser = targetUser;
    this->addMessage(builder.release(), MessageContext::Original);
}

void Channel::addOrReplaceTimeout(MessagePtr message, const QDateTime &now)
{
    const auto user = message->targetUser;
    MessagePtr pending;
    const auto recent = this->getMessageSnapshot(20);
    const auto recentStart = this->messages_.size() - recent.size();
    addOrReplaceChannelTimeout(
        recent, std::move(message), now,
        [this, recentStart](auto idx, auto msg, auto replacement) {
            this->replaceMessage(recentStart + static_cast<size_t>(idx), msg,
                                 replacement);
        },
        [&pending](auto msg) {
            pending = std::move(msg);
        },
        false);
    for (const auto &msg : this->findUserCandidates(user))
    {
        if (msg->loginName == user &&
            msg->flags.hasNone(
                {MessageFlag::ModerationAction, MessageFlag::Whisper}))
        {
            msg->flags.set(MessageFlag::Disabled);
            msg->flags.set(MessageFlag::InvalidReplyTarget);
        }
    }
    if (pending)
    {
        this->addMessage(pending, MessageContext::Original);
    }
}

void Channel::addOrReplaceClearChat(MessagePtr message, const QDateTime &now)
{
    const auto recent = this->getMessageSnapshot(20);
    const auto recentStart = this->messages_.size() - recent.size();
    addOrReplaceChannelClear(
        recent, std::move(message), now,
        [this, recentStart](auto idx, auto msg, auto replacement) {
            this->replaceMessage(recentStart + static_cast<size_t>(idx), msg,
                                 replacement);
        },
        [this](auto msg) {
            this->addMessage(msg, MessageContext::Original);
        });
}

void Channel::disableAllMessages()
{
    for (const auto &message : this->getMessageSnapshot())
    {
        if (message->flags.hasAny({MessageFlag::System, MessageFlag::Timeout,
                                   MessageFlag::Whisper}))
        {
            continue;
        }

        message->flags.set(MessageFlag::Disabled);
    }
}

void Channel::addMessagesAtStart(const std::vector<MessagePtr> &_messages)
{
    RecursionGuard g{&this->recursionCount_};
    if (!this->canRecurse())
    {
        return;
    }

    for (const auto &msg : _messages)
    {
        msg->freeze();
    }

    std::vector<MessagePtr> addedMessages =
        this->messages_.pushFront(_messages);

    // Newest first, because the index has the newest message for each ID
    for (const auto &msg : addedMessages | std::views::reverse)
    {
        if (this->messageIDIndexValid_ && !msg->id.isEmpty())
        {
            this->messageIDIndex_.try_emplace(msg->id, msg);
        }
        if (this->userTagsValid_)
        {
            this->userTags_.push_front(userTag(*msg));
        }
    }

    if (addedMessages.size() != 0)
    {
        this->messagesAdded(addedMessages);
        this->messagesAddedAtStart.invoke(addedMessages);
    }
}

void Channel::resetMessages(std::vector<MessagePtr> messages)
{
    // Freezing would touch every message, which is slow for long histories
    assert(std::ranges::all_of(messages, [](const auto &msg) {
        return msg->frozen;
    }));

    this->messages_.replaceAll(std::move(messages));
    this->invalidateIndices();
}

std::vector<MessagePtr> Channel::takeMessages()
{
    this->invalidateIndices();
    return this->messages_.takeAll();
}

void Channel::fillInMissingMessages(const std::vector<MessagePtr> &messages)
{
    if (messages.empty())
    {
        return;
    }

    RecursionGuard g{&this->recursionCount_};
    if (!this->canRecurse())
    {
        return;
    }

    for (const auto &msg : messages)
    {
        msg->freeze();
    }

    if (this->messages_.empty())
    {
        // There are no messages in this channel yet so we can just insert them
        // at the front in order
        this->messages_.pushFront(messages);
        this->invalidateIndices();
        this->messagesAdded(messages);
        this->filledInMessages.invoke(messages, FilledInRange{});
        return;
    }

    const auto oldest = std::ranges::min_element(
        messages, {}, [](const auto &msg) -> const QDateTime & {
            return msg->timestamp;
        });
    const auto tailStart = this->fillInStart((*oldest)->timestamp);
    const auto snapshot =
        this->messages_.lastN(this->messages_.size() - tailStart);

    std::unordered_set<QString> existingMessageIds;
    existingMessageIds.reserve(snapshot.size());

    // First, collect the ids of the messages already present in the channel
    for (const auto &msg : snapshot)
    {
        if (msg->flags.has(MessageFlag::System) || msg->id.isEmpty())
        {
            continue;
        }

        existingMessageIds.insert(msg->id);
    }

    std::vector<MessagePtr> incoming;
    incoming.reserve(messages.size());
    for (const auto &msg : messages)
    {
        if (!msg->id.isEmpty() && !existingMessageIds.insert(msg->id).second)
        {
            continue;
        }
        if (this->messageIDIndexValid_)
        {
            const auto it = this->messageIDIndex_.find(msg->id);
            const auto existing = it == this->messageIDIndex_.end()
                                      ? nullptr
                                      : it->second.lock();
            if (existing && !existing->flags.has(MessageFlag::System))
            {
                continue;
            }
        }
        incoming.push_back(msg);
    }
    if (incoming.empty())
    {
        return;
    }
    std::stable_sort(incoming.begin(), incoming.end(),
                     [](const auto &a, const auto &b) {
                         return a->timestamp < b->timestamp;
                     });
    size_t next = 0;
    const auto skipOlder = [&](const MessagePtr &msg, auto &&onSkipped) {
        while (next < snapshot.size() &&
               (snapshot[next]->flags.has(MessageFlag::System) ||
                snapshot[next]->timestamp <= msg->timestamp))
        {
            onSkipped(snapshot[next++]);
        }
    };
    // Messages before the first new one stay where they are
    skipOlder(incoming.front(), [](const auto &) {});
    const auto firstChanged = tailStart + next;

    std::vector<MessagePtr> merged;
    merged.reserve(snapshot.size() - next + incoming.size());
    for (const auto &msg : incoming)
    {
        skipOlder(msg, [&](const auto &older) {
            merged.push_back(older);
        });
        merged.push_back(msg);
    }
    merged.insert(merged.end(),
                  snapshot.begin() + static_cast<std::ptrdiff_t>(next),
                  snapshot.end());

    if (this->userTagsValid_)
    {
        this->userTags_.erase_end(this->messages_.size() - firstChanged);
        for (const auto &msg : merged)
        {
            this->userTags_.push_back(userTag(*msg));
        }
    }
    const auto evicted = this->messages_.replaceTail(firstChanged, merged);
    if (this->messageIDIndexValid_)
    {
        for (const auto &msg : incoming)
        {
            if (!msg->id.isEmpty())
            {
                this->messageIDIndex_[msg->id] = msg;
            }
        }
        for (const auto &msg : evicted)
        {
            this->unindexMessageID(msg);
        }
    }

    this->messagesAdded(incoming);

    const auto removed = std::min(evicted.size(), firstChanged);
    this->filledInMessages.invoke(incoming,
                                  FilledInRange{
                                      .removedFromStart = removed,
                                      .firstChanged = firstChanged - removed,
                                  });
}

size_t Channel::fillInStart(const QDateTime &oldest) const
{
    if (this->messages_.size() < INDEX_MESSAGE_COUNT)
    {
        return 0;
    }

    // Usually, the missing messages are recent ones, e.g. after reconnecting.
    // Go back until everything is clearly older than them. Messages are mostly
    // sorted by time, but not strictly, and the history can have slightly
    // different timestamps for the same message.
    constexpr qint64 MARGIN_MS = 60 * 1000;
    constexpr size_t OLDER_MESSAGES = 64;
    const auto cutoff = oldest.addMSecs(-MARGIN_MS);
    size_t older = 0;
    return this->messages_
        .rfindIndex([&](const MessagePtr &msg) {
            if (msg->flags.has(MessageFlag::System))
            {
                return false;  // these have the local time
            }
            older = msg->timestamp < cutoff ? older + 1 : 0;
            return older == OLDER_MESSAGES;
        })
        .value_or(0);
}

void Channel::invalidateIndices()
{
    this->messageIDIndex_.clear();
    this->messageIDIndexValid_ = false;
    this->userTags_.clear();
    this->userTagsValid_ = false;
}

void Channel::unindexMessageID(const MessagePtr &message)
{
    if (!this->messageIDIndexValid_)
    {
        return;
    }
    auto it = this->messageIDIndex_.find(message->id);
    if (it != this->messageIDIndex_.end() && it->second.lock() == message)
    {
        this->messageIDIndex_.erase(it);
    }
}

void Channel::indexReplacement(size_t index, const MessagePtr &prev,
                               const MessagePtr &replacement)
{
    if (prev->id == replacement->id)
    {
        replacement->replyCount =
            std::max(replacement->replyCount, prev->replyCount);
    }
    if (this->messageIDIndexValid_)
    {
        this->unindexMessageID(prev);
        if (!replacement->id.isEmpty())
        {
            this->messageIDIndex_.try_emplace(replacement->id, replacement);
        }
    }
    if (this->userTagsValid_)
    {
        this->userTags_[index] = userTag(*replacement);
    }
}

void Channel::replaceMessage(const MessagePtr &message,
                             const MessagePtr &replacement)
{
    RecursionGuard g{&this->recursionCount_};
    if (!this->canRecurse())
    {
        return;
    }

    replacement->freeze();
    int index = this->messages_.replaceItem(message, replacement);

    if (index >= 0)
    {
        this->indexReplacement(static_cast<size_t>(index), message,
                               replacement);
        this->messageReplaced.invoke((size_t)index, message, replacement);
    }
}

void Channel::replaceMessage(size_t index, const MessagePtr &replacement)
{
    RecursionGuard g{&this->recursionCount_};
    if (!this->canRecurse())
    {
        return;
    }

    replacement->freeze();

    MessagePtr prev;
    if (this->messages_.replaceItem(index, replacement, &prev))
    {
        this->indexReplacement(index, prev, replacement);
        this->messageReplaced.invoke(index, prev, replacement);
    }
}

void Channel::replaceMessage(size_t hint, const MessagePtr &message,
                             const MessagePtr &replacement)
{
    RecursionGuard g{&this->recursionCount_};
    if (!this->canRecurse())
    {
        return;
    }

    replacement->freeze();

    auto index = this->messages_.replaceItem(hint, message, replacement);
    if (index >= 0)
    {
        this->indexReplacement(static_cast<size_t>(index), message,
                               replacement);
        this->messageReplaced.invoke(static_cast<size_t>(index), message,
                                     replacement);
    }
}

void Channel::disableMessage(const QString &messageID)
{
    auto msg = this->findMessageByID(messageID);
    if (msg != nullptr)
    {
        msg->flags.set(MessageFlag::Disabled);
    }
}

void Channel::clearMessages()
{
    RecursionGuard g{&this->recursionCount_};
    if (!this->canRecurse())
    {
        return;
    }

    this->messages_.clear();
    this->invalidateIndices();
    this->messagesCleared.invoke();
}

MessagePtr Channel::findMessageByID(QStringView messageID)
{
    // Small queues are cheaper to scan than to maintain a hash table.
    if (this->messages_.size() >= INDEX_MESSAGE_COUNT && !messageID.isEmpty())
    {
        if (!this->messageIDIndexValid_)
        {
            this->messageIDIndex_.clear();
            this->messages_.forEach([this](const auto &msg) {
                if (!msg->id.isEmpty())
                {
                    this->messageIDIndex_[msg->id] = msg;
                }
            });
            this->messageIDIndexValid_ = true;
        }
        auto it = this->messageIDIndex_.find(messageID.toString());
        return it == this->messageIDIndex_.end() ? nullptr : it->second.lock();
    }
    MessagePtr res;

    if (auto msg = this->messages_.rfind([messageID](const MessagePtr &msg) {
            return msg->id == messageID;
        });
        msg)
    {
        res = *msg;
    }

    return res;
}

std::vector<MessagePtr> Channel::findUserCandidates(const QString &login)
{
    if (!this->userTagsValid_)
    {
        this->userTags_.clear();
        this->userTags_.set_capacity(this->messages_.limit());
        this->messages_.forEach([this](const auto &msg) {
            this->userTags_.push_back(userTag(*msg));
        });
        this->userTagsValid_ = true;
    }
    assert(this->userTags_.size() == this->messages_.size());

    const auto tag = loginTag(login);
    std::vector<size_t> indices;
    size_t index = 0;
    for (const auto userTag : this->userTags_)
    {
        if (userTag == tag || userTag == ANY_USER_TAG)
        {
            indices.push_back(index);
        }
        ++index;
    }
    return this->messages_.pick(indices);
}

std::optional<size_t> Channel::indexOf(const MessagePtr &message) const
{
    return this->messages_.rfindIndex([&](const MessagePtr &msg) {
        return msg == message;
    });
}

void Channel::applySimilarityFilters(const MessagePtr &message) const
{
    if (!getSettings()->similarityEnabled)
    {
        return;
    }
    setSimilarityFlags(
        message,
        this->messages_.lastN(static_cast<size_t>(std::max(
            0, getSettings()->hideSimilarMaxMessagesToCheck.getValue()))));
}

MessageSinkTraits Channel::sinkTraits() const
{
    return {
        MessageSinkTrait::AddMentionsToGlobalChannel,
        MessageSinkTrait::RequiresKnownChannelPointReward,
        MessageSinkTrait::UpdateCurrentUserState,
    };
}

bool Channel::canSendMessage() const
{
    return false;
}

bool Channel::isWritable() const
{
    using Type = Channel::Type;
    auto type = this->getType();
    return type != Type::TwitchMentions && type != Type::TwitchLive &&
           type != Type::TwitchAutomod;
}

void Channel::sendMessage(const QString &message)
{
}

bool Channel::isMod() const
{
    return false;
}

bool Channel::isBroadcaster() const
{
    return false;
}

bool Channel::hasModRights() const
{
    return this->isMod() || this->isBroadcaster();
}

bool Channel::hasHighRateLimit() const
{
    return this->isMod() || this->isBroadcaster();
}

bool Channel::isLive() const
{
    return false;
}

bool Channel::isRerun() const
{
    return false;
}

bool Channel::shouldIgnoreHighlights() const
{
    return this->type_ == Type::TwitchAutomod ||
           this->type_ == Type::TwitchMentions ||
           this->type_ == Type::TwitchWhispers;
}

bool Channel::canReconnect() const
{
    return false;
}

void Channel::reconnect()
{
}

QString Channel::getCurrentStreamID() const
{
    return {};
}

std::shared_ptr<Channel> Channel::getEmpty()
{
    static std::shared_ptr<Channel> channel(new Channel("", Type::None));
    return channel;
}

void Channel::onConnected()
{
}

void Channel::messageRemovedFromStart(const MessagePtr &msg)
{
}

void Channel::messagesAdded(std::span<const MessagePtr> /*messages*/)
{
}

bool Channel::canRecurse() const noexcept
{
    return this->recursionCount_ < MAX_RECURSION;
}

//
// Indirect channel
//
IndirectChannel::Data::Data(ChannelPtr _channel, Channel::Type _type)
    : channel(std::move(_channel))
    , type(_type)
{
}

IndirectChannel::IndirectChannel(ChannelPtr channel, Channel::Type type)
    : data_(std::make_unique<Data>(std::move(channel), type))
{
}

ChannelPtr IndirectChannel::get() const
{
    return this->data_->channel;
}

void IndirectChannel::reset(ChannelPtr channel)
{
    assert(this->data_->type != Channel::Type::Direct);

    this->data_->channel = std::move(channel);
    this->data_->changed.invoke();
}

pajlada::Signals::NoArgSignal &IndirectChannel::getChannelChanged()
{
    return this->data_->changed;
}

Channel::Type IndirectChannel::getType() const
{
    if (this->data_->type == Channel::Type::Direct)
    {
        return this->get()->getType();
    }

    return this->data_->type;
}

}  // namespace chatterino
