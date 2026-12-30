// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QByteArray>
#include <QColor>
#include <QDateTime>
#include <QJsonObject>
#include <QString>

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

/// Parsers for the JSON that youtube.com itself uses ("Innertube").
///
/// None of this is documented and it can change at any time. Everything here is
/// free of side effects, and anything that's missing or unknown is skipped.
namespace chatterino::youtube {

/// A piece of a chat message
struct Run {
    /// The text, or how an emoji is written in text. For standard emojis,
    /// that's the emoji itself.
    QString text;
    /// Only set for YouTube's own and channel emojis
    QString emojiUrl;
    /// Target if this is a link
    QString link;

    bool operator==(const Run &other) const = default;
};

struct Author {
    QString channelID;
    /// The handle without '@', or the channel ID if there's no handle
    QString login;
    QString displayName;
    QString avatarUrl;
    bool isOwner = false;
    bool isModerator = false;
    bool isVerified = false;
    /// Set for channel members
    QString memberBadgeUrl;
    QString memberBadgeTooltip;
};

struct ChatItem {
    enum class Kind : std::uint8_t {
        Text,
        /// Super Chats and Super Stickers
        Paid,
        /// Joined as a member, or shared a milestone
        Membership,
        /// Gifted memberships or Jewels
        Gift,
    };

    Kind kind = Kind::Text;
    QString id;
    QDateTime timestamp;
    Author author;
    std::vector<Run> runs;
    /// What happened, for everything but regular messages. For example
    /// "$5.00", "Member for 6 months" or "Gifted 5 memberships".
    QString eventText;
    /// The color YouTube uses for this Super Chat
    QColor eventColor;
};

struct ChatEvent {
    enum class Kind : std::uint8_t {
        Add,
        /// Replace `targetID` with `item`. YouTube also uses this to show
        /// messages that were held back, so the target may have never been
        /// shown.
        Replace,
        /// Delete the message with the ID `targetID`
        DeleteMessage,
        /// Delete all messages by the channel with the ID `targetID`
        DeleteAuthor,
    };

    Kind kind = Kind::Add;
    ChatItem item;
    QString targetID;
};

/// The popout chat page
struct ChatPage {
    /// Token for the chat with all messages ("Live chat", not "Top chat").
    /// Empty if there's no live chat.
    QString continuation;
    /// Why there's no chat, e.g. "Chat is disabled for this live stream."
    QString unavailableReason;
    QString clientVersion;
};

/// One response with new messages
struct ChatUpdate {
    /// Token for the next request. Empty if the chat ended.
    QString continuation;
    std::vector<ChatEvent> events;
};

struct VideoInfo {
    QString videoID;
    QString title;
    QString channelID;
    QString channelName;
    bool isLive = false;
    bool isUpcoming = false;
    QDateTime startedAt;
};

struct ResolvedUrl {
    /// Set if the link leads to a video (for ".../live": the current stream)
    QString videoID;
    /// Set if the link leads to a channel (for ".../live": nothing is live)
    QString channelID;
};

ChatPage parseChatPage(const QByteArray &html);
ChatUpdate parseChatUpdate(const QJsonObject &root);
/// Returns none if there's no such video
std::optional<VideoInfo> parseVideoInfo(const QJsonObject &root);
ResolvedUrl parseResolvedUrl(const QJsonObject &root);

}  // namespace chatterino::youtube
