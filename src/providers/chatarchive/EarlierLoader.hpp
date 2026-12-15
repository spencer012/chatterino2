// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "providers/chatarchive/ChatArchiveTypes.hpp"

#include <pajlada/signals/signal.hpp>
#include <QDateTime>
#include <QString>

#include <cstdint>
#include <memory>
#include <optional>

namespace chatterino {

class Channel;
class TwitchChannel;

}  // namespace chatterino

namespace chatterino::chatarchive {

/// How far back one "load earlier messages" action reaches
struct EarlierAmount {
    enum class Kind : std::uint8_t {
        /// The previous 15 minutes, but at least 200 and at most 5,000 lines
        Standard,
        /// A time span before the oldest loaded message
        Minutes,
        /// Everything back to a point in time
        Since,
        /// As much as the channel can hold
        Fill,
    };

    Kind kind = Kind::Standard;
    int minutes = 0;
    QDateTime since;

    static EarlierAmount standard()
    {
        return {};
    }
    static EarlierAmount span(int minutes)
    {
        return {.kind = Kind::Minutes, .minutes = minutes};
    }
    static EarlierAmount back(const QDateTime &since)
    {
        return {.kind = Kind::Since, .since = since};
    }
    static EarlierAmount fill()
    {
        return {.kind = Kind::Fill};
    }
};

/// What a view shows about loading earlier messages
struct EarlierState {
    /// Whether earlier messages can be loaded here at all
    bool available = false;
    bool loading = false;
    /// The archive has nothing older
    bool exhausted = false;
    /// The channel holds as many messages as it may
    bool full = false;
    /// Result of the last load, empty if there was none
    QString status;
    /// Time of the oldest loaded message
    QDateTime oldest;

    bool operator==(const EarlierState &) const = default;
};

/// Puts older messages from the archive in front of a channel's messages.
///
/// A load never puts more messages into the channel than its message limit.
/// Must be used from the GUI thread.
class EarlierLoader
{
public:
    /// @param source The channel whose recorded chat is loaded. Its emotes and
    ///               badges are used to build the messages.
    /// @param target The channel that receives the messages. For a split this
    ///               is @a source itself, a usercard has its own channel.
    EarlierLoader(std::weak_ptr<TwitchChannel> source,
                  std::weak_ptr<Channel> target);

    /// Limits the loader to one user's messages and the moderation actions
    /// against them. Either value may be empty.
    void setUser(const QString &userID, const QString &userLogin);

    void load(const EarlierAmount &amount);

    /// Stops a running load. Messages loaded so far stay.
    void cancel();

    /// Forgets how the last load ended, e.g. after the target was replaced
    void reset(std::weak_ptr<Channel> target);

    EarlierState state() const;

    pajlada::Signals::NoArgSignal stateChanged;

private:
    struct Operation {
        /// Lines with this time or later are wanted. Empty: no lower bound
        std::optional<qint64> windowStartMs;
        std::optional<qint64> beforeMs;
        QString cursor;
        size_t maxLines = 0;
        size_t minLines = 0;
        size_t loadedLines = 0;
        size_t addedMessages = 0;
        bool firstPage = true;
    };

    void requestPage();
    void onPage(RawPage page);
    void finish(const QString &status);

    std::weak_ptr<TwitchChannel> source_;
    std::weak_ptr<Channel> target_;
    QString userID_;
    QString userLogin_;

    Operation operation_;
    bool loading_ = false;
    bool exhausted_ = false;
    QString status_;
    /// Changes whenever a running load must be abandoned
    uint64_t generation_ = 0;
    /// Lets callbacks notice that the loader is gone
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace chatterino::chatarchive
