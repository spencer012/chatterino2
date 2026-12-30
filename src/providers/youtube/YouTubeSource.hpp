// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QString>
#include <QStringView>
#include <QUrl>

#include <cstdint>
#include <optional>

namespace chatterino {

/// What a YouTube split follows: a channel (whichever stream is live there) or
/// one specific video.
struct YouTubeSource {
    enum class Kind : std::uint8_t {
        Handle,
        ChannelID,
        Video,
    };

    Kind kind = Kind::Handle;
    /// Handle without the '@' (lowercase), channel ID (UC...) or video ID
    QString value;

    /// Parses what a user might paste: a handle, a channel ID, or a link to a
    /// channel, a stream or its popout chat.
    static std::optional<YouTubeSource> fromUserInput(const QString &input);

    /// The reverse of #channelName
    static std::optional<YouTubeSource> fromChannelName(const QString &name);

    /// The name of the Chatterino channel (`Channel::getName`).
    ///
    /// These always contain a character that's not allowed in Twitch logins, so
    /// that nothing that looks channels up by name can mix up a streamer's
    /// Twitch and YouTube channel. They're also valid folder names (for logs).
    QString channelName() const;

    /// Something short that #fromUserInput accepts
    QString userInput() const;

    /// The link to the channel or video
    QUrl url() const;

    bool operator==(const YouTubeSource &other) const = default;
};

/// Whether @a name is the name of a YouTube channel (see
/// YouTubeSource::channelName).
bool isYouTubeChannelName(QStringView name);

}  // namespace chatterino
