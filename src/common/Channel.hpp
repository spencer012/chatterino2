// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "common/enums/MessageContext.hpp"
#include "controllers/completion/TabCompletionModel.hpp"
#include "messages/LimitedQueue.hpp"
#include "messages/MessageFlag.hpp"
#include "messages/MessageSink.hpp"
#include "util/QStringHash.hpp"

#include <boost/circular_buffer.hpp>
#include <magic_enum/magic_enum.hpp>
#include <pajlada/signals/signal.hpp>
#include <QDate>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>

namespace chatterino {

struct Message;
using MessagePtr = std::shared_ptr<const Message>;
using MessagePtrMut = std::shared_ptr<Message>;

class Channel : public std::enable_shared_from_this<Channel>, public MessageSink
{
public:
    // This is for Lua. See scripts/make_luals_meta.py
    /**
     * @exposeenum c2.ChannelType
     */
    enum class Type : std::uint8_t {
        /// This channel may not be backed by a real channel.
        ///
        /// Messages sent to this channel are not logged.
        None,
        /// Direct
        Direct,
        /// Twitch
        Twitch,
        /// TwitchWhispers
        TwitchWhispers,
        /// TwitchWatching
        TwitchWatching,
        /// TwitchMentions
        TwitchMentions,
        /// TwitchLive
        TwitchLive,
        /// TwitchAutomod
        TwitchAutomod,
        /// TwitchEnd
        TwitchEnd,
        /// Misc
        Misc,
        /// Live chat on YouTube (YouTubeChannel)
        YouTube,
    };

    explicit Channel(const QString &name, Type type,
                     std::optional<size_t> messageLimit = std::nullopt);
    ~Channel() override;

    // SIGNALS
    pajlada::Signals::Signal<MessagePtr &, std::optional<MessageFlags>>
        messageAppended;
    pajlada::Signals::Signal<std::vector<MessagePtr> &> messagesAddedAtStart;
    /// (index, prev-message, replacement)
    pajlada::Signals::Signal<size_t, const MessagePtr &, const MessagePtr &>
        messageReplaced;
    /// Describes how #fillInMissingMessages changed the messages. Only the end
    /// changes, so that views don't have to go through the whole history.
    struct FilledInRange {
        /// How many messages were removed from the start to make room
        size_t removedFromStart = 0;
        /// Index of the first message (after the removal) that's different
        size_t firstChanged = 0;
    };
    /// Invoked with the messages that were filled in using time received
    pajlada::Signals::Signal<const std::vector<MessagePtr> &,
                             const FilledInRange &>
        filledInMessages;
    pajlada::Signals::NoArgSignal displayNameChanged;
    pajlada::Signals::NoArgSignal messagesCleared;
    /// Invoked after Message::replyCount of messages in this channel changed
    pajlada::Signals::NoArgSignal replyCountsChanged;
    pajlada::Signals::Signal<size_t> messageLimitChanged;

    Type getType() const;
    const QString &getName() const;
    virtual const QString &getDisplayName() const;
    virtual const QString &getLocalizedName() const;
    bool isTwitchChannel() const;
    virtual bool isEmpty() const;

    std::vector<MessagePtr> getMessageSnapshot() const;
    std::vector<MessagePtr> getMessageSnapshot(size_t nItems) const;

    /// Essentially the same as #getMessageSnapshot(size_t), but the returned
    /// vector holds `std::shared_ptr<Message>`. This should only be used in
    /// plugins, because they take messages as `Message` but check that they're
    /// frozen.
    std::vector<MessagePtrMut> getMessageSnapshotMut(size_t nItems) const;

    /// Returns up to @a nItems messages from the top (the oldest ones)
    std::vector<MessagePtr> getOldestMessages(size_t nItems) const;

    /// Returns the last message (the one at the bottom). If the channel has no
    /// messages, this will return an empty shared pointer.
    MessagePtr getLastMessage() const;

    // MESSAGES
    // overridingFlags can be filled in with flags that should be used instead
    // of the message's flags. This is useful in case a flag is specific to a
    // type of split
    void addMessage(
        MessagePtr message, MessageContext context,
        std::optional<MessageFlags> overridingFlags = std::nullopt) final;
    void addMessagesAtStart(const std::vector<MessagePtr> &messages_);
    /// Replaces all messages with the newest ones of @a messages without
    /// invoking any signals. Only use this on channels nothing shows yet.
    /// @a messages must already be frozen, like the messages of any channel.
    void resetMessages(std::vector<MessagePtr> messages);
    /// Removes all messages without invoking any signals and returns them.
    /// Only use this on channels nothing shows anymore.
    std::vector<MessagePtr> takeMessages();

    void addSystemMessage(const QString &contents);
    void addSystemMessage(const QString &contents, const QString &targetUser);

    /// Inserts the given messages in order by Message::timestamp.
    void fillInMissingMessages(const std::vector<MessagePtr> &messages);

    void addOrReplaceTimeout(MessagePtr message, const QDateTime &now) final;
    void addOrReplaceClearChat(MessagePtr message, const QDateTime &now) final;
    void disableAllMessages() final;
    void replaceMessage(const MessagePtr &message,
                        const MessagePtr &replacement);
    void replaceMessage(size_t index, const MessagePtr &replacement);
    void replaceMessage(size_t hint, const MessagePtr &message,
                        const MessagePtr &replacement);
    void disableMessage(const QString &messageID);

    /// Removes all messages from this channel and invokes #messagesCleared
    void clearMessages();

    MessagePtr findMessageByID(QStringView messageID) final;

    /// Returns the messages that may be from or about the user with the login
    /// name @a login, oldest first.
    ///
    /// This has all messages from the user (names are compared case
    /// insensitively), but also some unrelated ones, so callers need to check
    /// the messages. It doesn't have to read every message to find them.
    std::vector<MessagePtr> findUserCandidates(const QString &login);

    /// Returns the index of @a message, or none if it isn't in this channel
    std::optional<size_t> indexOf(const MessagePtr &message) const;

    bool hasMessages() const;

    size_t countMessages() const;
    size_t messageLimit() const;
    size_t messageIDIndexSize() const;
    void setMessageLimit(size_t limit);

    void applySimilarityFilters(const MessagePtr &message) const final;

    MessageSinkTraits sinkTraits() const final;

    // CHANNEL INFO
    virtual bool canSendMessage() const;
    virtual bool isWritable() const;  // whether split input will be usable
    virtual void sendMessage(const QString &message);
    virtual bool isMod() const;
    virtual bool isBroadcaster() const;
    virtual bool hasModRights() const;
    virtual bool hasHighRateLimit() const;
    virtual bool isLive() const;
    virtual bool isRerun() const;
    virtual bool shouldIgnoreHighlights() const;
    virtual bool canReconnect() const;
    virtual void reconnect();
    virtual QString getCurrentStreamID() const;

    static std::shared_ptr<Channel> getEmpty();

    TabCompletionModel *completionModel;
    QDate lastDate_;

protected:
    virtual void onConnected();
    virtual void messageRemovedFromStart(const MessagePtr &msg);
    /// Called after @a messages were added (but not for replacements), before
    /// the signals are invoked.
    virtual void messagesAdded(std::span<const MessagePtr> messages);
    QString platform_;

private:
    bool canRecurse() const noexcept;

    void invalidateIndices();
    void indexReplacement(size_t index, const MessagePtr &prev,
                          const MessagePtr &replacement);
    void unindexMessageID(const MessagePtr &message);
    /// Where messages with a timestamp of @a oldest or newer may need to go
    size_t fillInStart(const QDateTime &oldest) const;

    const QString name_;
    LimitedQueue<MessagePtr> messages_;
    pajlada::Signals::SignalHolder historySettingsConnections_;
    std::unordered_map<QString, std::weak_ptr<const Message>> messageIDIndex_;
    bool messageIDIndexValid_ = false;
    /// A hash of the user for each message in `messages_`. Going through the
    /// messages themselves is slow for long histories, as every one of them is
    /// a cache miss, or a page fault if it wasn't used for a while.
    /// Built once it's needed, like `messageIDIndex_`.
    boost::circular_buffer<uint32_t> userTags_;
    bool userTagsValid_ = false;
    Type type_;
    bool anythingLogged_ = false;

    /// Recursion count for message signals.
    ///
    /// This is intended to prevent _trivial_ infinite recursion of signals
    /// (e.g. unconditionally adding a message in `messageAppended`). It is not
    /// intended to prevent all infinite recursion. That will still crash the
    /// program.
    uint8_t recursionCount_ = 0;

    QTimer clearCompletionModelTimer_;
};

using ChannelPtr = std::shared_ptr<Channel>;

class IndirectChannel
{
    struct Data {
        ChannelPtr channel;
        Channel::Type type;
        pajlada::Signals::NoArgSignal changed;

        Data(ChannelPtr channel, Channel::Type type);
    };

public:
    IndirectChannel(ChannelPtr channel,
                    Channel::Type type = Channel::Type::Direct);

    ChannelPtr get() const;
    void reset(ChannelPtr channel);
    pajlada::Signals::NoArgSignal &getChannelChanged();
    Channel::Type getType() const;

private:
    std::shared_ptr<Data> data_;
};

constexpr std::optional<std::string_view> qmagicenumSerializedName(
    Channel::Type value) noexcept
{
    using Type = Channel::Type;

    switch (value)
    {
        case Type::Twitch:
            return "twitch";
        case Type::TwitchAutomod:
            return "automod";
        case Type::TwitchMentions:
            return "mentions";
        case Type::TwitchWatching:
            return "watching";
        case Type::TwitchWhispers:
            return "whispers";
        case Type::TwitchLive:
            return "live";
        case Type::Misc:
            return "misc";
        case Type::YouTube:
            return "youtube";

        case Type::None:
        case Type::Direct:
        case Type::TwitchEnd:
            return std::nullopt;  // FIXME: Remove these (#5703)
    }
    return std::nullopt;
}

}  // namespace chatterino
