// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QDateTime>
#include <QString>
#include <QStringList>

#include <optional>
#include <vector>

namespace chatterino::chatarchive {

/// Selects recorded chat lines of one channel.
///
/// The archive returns the newest `limit` lines that match, oldest first.
struct IrcQuery {
    int limit = 800;
    /// Only lines before this time (milliseconds since epoch, exclusive)
    std::optional<qint64> beforeMs;
    /// Only lines at or after this time (milliseconds since epoch)
    std::optional<qint64> afterMs;
    /// Continues an earlier query further into the past. Replaces `beforeMs`.
    QString cursor;
    /// Only lines of this user, and the moderation actions against them
    QString userID;
    QString userLogin;
};

/// One page of recorded chat as raw IRC lines, oldest first
struct RawPage {
    QStringList lines;
    qint64 oldestMs = 0;
    qint64 newestMs = 0;
    /// Whether older matching lines exist
    bool hasMore = false;
    /// Cursor for the page before this one
    QString prevCursor;
};

struct ArchivedChannel {
    QString login;
    QString roomID;
    /// Earlier logins of the channel
    QStringList aliases;
    /// `configured` (recorded live), `import_only`, `disabled` or
    /// `discovered_shared_only`
    QString status;
    /// Whether the archive is recording this channel right now
    bool collecting = false;
    QDateTime firstMessageAt;
    QDateTime lastMessageAt;
};

struct UserNameSeen {
    QString login;
    QString displayName;
    QDateTime firstSeenAt;
    QDateTime lastSeenAt;
};

/// What the archive knows about one user in one channel.
///
/// Every field is optional because the archive leaves out what it cannot
/// answer quickly.
struct UserChannelStats {
    struct OtherChannel {
        QString login;
        qint64 messages = 0;
    };

    QString userID;
    QString login;
    QString displayName;
    /// Every name the archive has seen the user under, in any channel
    std::vector<UserNameSeen> names;

    std::optional<qint64> messages;
    std::optional<qint64> importedMessages;
    QDateTime firstMessageAt;
    QDateTime lastMessageAt;
    std::optional<qint64> messages24h;
    std::optional<qint64> messages7d;
    std::optional<qint64> messages30d;
    std::optional<qint64> activeDays;

    std::optional<qint64> timeouts;
    std::optional<qint64> timeoutSeconds;
    QDateTime lastTimeoutAt;
    std::optional<qint64> lastTimeoutSeconds;
    std::optional<qint64> bans;
    QDateTime lastBanAt;
    std::optional<qint64> deletedMessages;

    /// Months subscribed, from the badge of their latest message or else
    /// from their last sub notice
    std::optional<qint64> subMonths;
    /// "Prime", "Tier 1" ... "Tier 3"
    QString subTier;
    std::optional<qint64> subNotices;
    QDateTime firstSubAt;
    QDateTime lastSubAt;
    std::optional<qint64> giftedSubs;
    std::optional<qint64> receivedGifts;
    std::optional<qint64> bits;

    /// Across all archived channels
    QDateTime firstSeenAt;
    QDateTime lastSeenAt;
    std::optional<qint64> otherChannels;
    /// The other archived channels they write the most in
    std::vector<OtherChannel> topOtherChannels;

    /// False if a part of the answer hit its time limit, so counts are lower
    /// bounds or missing
    bool complete = true;
};

enum class ErrorKind {
    /// The archive is turned off or not configured
    Disabled,
    /// The archive does not know the channel or user
    NotFound,
    /// The token was rejected
    Unauthorized,
    /// The archive could not be reached (not on the tailnet, timeout)
    Unreachable,
    /// The archive was too busy after several attempts
    Busy,
    Other,
};

struct Error {
    ErrorKind kind = ErrorKind::Other;
    QString message;
};

}  // namespace chatterino::chatarchive
