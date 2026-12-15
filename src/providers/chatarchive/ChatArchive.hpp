// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "providers/chatarchive/ChatArchiveTypes.hpp"

#include <pajlada/signals/signal.hpp>
#include <QDate>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <optional>
#include <unordered_set>
#include <vector>

namespace chatterino {

class TwitchChannel;
struct Message;
using MessagePtr = std::shared_ptr<const Message>;

}  // namespace chatterino

/// Client for the user's own chat archive (twitch-chat-logger, `/api/v1`).
///
/// The archive replays recorded chat as raw IRC lines, so its history goes
/// through the same message builder as live chat. Everything here must be
/// called from the GUI thread, and callbacks run on the GUI thread.
namespace chatterino::chatarchive {

/// Whether the archive is turned on and has a URL and token
bool isEnabled();

enum class Coverage {
    /// The list of archived channels has not been loaded (yet)
    Unknown,
    Archived,
    NotArchived,
};

Coverage coverage(const QString &channelLogin);
std::optional<ArchivedChannel> channelInfo(const QString &channelLogin);

/// Whether the list of archived channels is being loaded for the first time.
/// False once it is known, and also after loading it failed.
bool channelsPending();

/// Invoked after the list of archived channels was loaded or changed, and
/// after loading it failed
pajlada::Signals::NoArgSignal &channelsChanged();

/// Loads the list of archived channels again
void refreshChannels();

/// One line about the connection to the archive for the settings.
/// Changes together with `channelsChanged`.
QString statusText();

enum class Priority {
    /// Automatic loads. They fail right away while the archive is known to be
    /// unreachable, so callers can fall back to something else.
    Background,
    /// Loads the user asked for. They go first and always try the archive.
    Interactive,
};

using ErrorCallback = std::function<void(const Error &)>;

void fetchIrc(const QString &channel, const IrcQuery &query, Priority priority,
              std::function<void(RawPage)> onSuccess, ErrorCallback onError);

void fetchUserStats(const QString &channel, const QString &userID,
                    const QString &userLogin,
                    std::function<void(UserChannelStats)> onSuccess,
                    ErrorCallback onError);

struct BuildOptions {
    /// Date of the message shown right above these lines. A date line is added
    /// in front of the first line if it is from another day. Leave it invalid
    /// to never add a date line in front.
    QDate dateBefore;
    /// Date of the message shown right below these lines. A date line for it
    /// is added at the end if the last line is from another day.
    QDate dateAfter;
    /// Messages with these ids are left out (they are loaded already)
    std::shared_ptr<const std::unordered_set<QString>> skipIDs;
};

struct BuiltMessages {
    std::vector<MessagePtr> messages;
    /// Date of the last line, invalid if there were no lines
    QDate lastDate;
};

/// Builds messages out of recorded IRC lines like the message history does.
///
/// The work is spread over several turns of the event loop, so a page of
/// thousands of lines does not freeze the UI. @a onDone is not called if the
/// channel is gone by then.
void buildMessages(QStringList lines, std::weak_ptr<TwitchChannel> channel,
                   BuildOptions options,
                   std::function<void(BuiltMessages)> onDone);

/// Short text for a failed archive request, shown in the chat
QString describeError(const Error &error);

}  // namespace chatterino::chatarchive
