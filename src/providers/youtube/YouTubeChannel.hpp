// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "common/Channel.hpp"
#include "providers/youtube/YouTubeChatParser.hpp"
#include "providers/youtube/YouTubeMessageBuilder.hpp"
#include "providers/youtube/YouTubeSource.hpp"

#include <pajlada/signals/signal.hpp>
#include <QDateTime>
#include <QTimer>

#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace chatterino {

/// The live chat of a YouTube channel or video.
///
/// If this follows a channel, it connects to whatever is live there and waits
/// for the next stream once that ends.
///
/// Chat is read without an account through the API that youtube.com uses.
/// Sending messages isn't supported.
///
/// Only use this from the GUI thread.
class YouTubeChannel final : public Channel
{
public:
    enum class Status : std::uint8_t {
        Connecting,
        /// Nothing is live
        Offline,
        /// Connected to the chat of a stream that hasn't started
        Upcoming,
        Live,
    };

    /// Returns the open channel for @a source or creates it. Splits for the
    /// same source share one channel.
    static std::shared_ptr<YouTubeChannel> getOrCreate(
        const YouTubeSource &source);

    /// Returns the open channel with the given Channel::getName(), or null
    static std::shared_ptr<YouTubeChannel> find(const QString &channelName);

    /// Returns all open channels
    static std::vector<std::shared_ptr<YouTubeChannel>> all();

    /// Use #getOrCreate. Channels created with this don't connect.
    explicit YouTubeChannel(YouTubeSource source);

    const QString &getDisplayName() const override;
    const QString &getLocalizedName() const override;
    bool canSendMessage() const override;
    bool isWritable() const override;
    void sendMessage(const QString &message) override;
    bool isLive() const override;
    bool canReconnect() const override;
    void reconnect() override;
    QString getCurrentStreamID() const override;

    const YouTubeSource &source() const;
    Status status() const;
    /// Title, start and channel of the stream. Empty if nothing is live.
    const youtube::VideoInfo &video() const;
    /// The current stream, or the channel if nothing is live
    QUrl url() const;
    /// The popout chat of the current stream. Empty if nothing is live.
    QUrl chatUrl() const;

    /// For the split's header: " (live)" and the title, if enabled
    QString titleSuffix() const;
    /// For the split's header, as HTML
    QString tooltip() const;

    /// Finds someone who chatted here since the split was opened
    std::optional<youtube::Author> findAuthor(const QString &login) const;

    /// The Twitch channel whose BTTV, FFZ and 7TV emotes are shown here.
    /// This is saved in the settings.
    const QString &twitchEmoteChannel() const;
    void setTwitchEmoteChannel(const QString &login);

    /// Adds, replaces or deletes messages.
    ///
    /// @param isHistory These are from before we connected. They're put where
    ///                  they belong and don't trigger anything.
    void handleEvents(const std::vector<youtube::ChatEvent> &events,
                      bool isHistory);

    /// Invoked when the status or the stream's title changed
    pajlada::Signals::NoArgSignal statusChanged;

private:
    /// Starts from the beginning. Responses to earlier requests are ignored.
    void connect();
    void findStream();
    void loadVideo(const QString &videoID);
    void loadChatPage();
    void poll();
    void refreshVideo();

    void handleUpdate(const youtube::ChatUpdate &update);
    void connected();
    void streamEnded();
    void pollFailed(const QString &error, std::optional<int> httpStatus);
    /// @param reason is shown once, even if we retry many times
    void retryConnect(const QString &reason, std::chrono::milliseconds delay);

    void handleEvent(const youtube::ChatEvent &event);
    void addChatItem(const youtube::ChatItem &item);
    void replaceChatItem(const QString &targetID,
                         const youtube::ChatItem &item);
    void rememberAuthor(const youtube::Author &author);

    /// Messages arrive in batches. This shows them one after the other until
    /// we expect the next batch.
    void enqueue(std::vector<youtube::ChatEvent> events);
    void releaseQueued();

    void setStatus(Status status);
    /// Adds a system message, unless it's the same as the last notice
    void notice(const QString &text);
    void loadTwitchEmotes();
    void showEmoteNotice();

    /// Wraps a callback so that it's only run if this channel still exists and
    /// didn't reconnect in the meantime
    template <typename F>
    auto guarded(F callback);

    const YouTubeSource source_;
    QString displayName_;
    Status status_ = Status::Connecting;
    QString lastNotice_;

    youtube::VideoInfo video_;
    QString clientVersion_;
    QString continuation_;
    bool receivedHistory_ = false;
    uint64_t generation_ = 0;
    unsigned failures_ = 0;
    unsigned notLiveCount_ = 0;
    std::chrono::milliseconds pollInterval_{};

    /// Either waits for the next poll or for the next attempt to connect
    QTimer nextStepTimer_;
    bool nextStepIsPoll_ = false;
    QTimer refreshTimer_;

    std::deque<youtube::ChatEvent> queue_;
    QDateTime queueDeadline_;
    QTimer releaseTimer_;

    /// By lowercase login
    std::unordered_map<QString, youtube::Author> authors_;

    QString twitchEmoteChannel_;
    /// Why loading emotes failed, until it's shown
    QString emoteNotice_;
    youtube::ChannelEmotes emotes_;
};

}  // namespace chatterino
