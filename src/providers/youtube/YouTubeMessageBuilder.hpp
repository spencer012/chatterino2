// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "messages/MessageBuilder.hpp"
#include "providers/youtube/YouTubeChatParser.hpp"

#include <memory>
#include <utility>

namespace chatterino {

class Channel;
class EmoteMap;

namespace youtube {

/// Channel emotes from third parties. All of them may be null.
struct ChannelEmotes {
    std::shared_ptr<const EmoteMap> ffz;
    std::shared_ptr<const EmoteMap> bttv;
    std::shared_ptr<const EmoteMap> seventv;
};

/// Builds a message from a chat item.
///
/// This applies ignores, nicknames, highlights and emotes, like
/// MessageBuilder::makeIrcMessage does for Twitch. Nothing in here uses the
/// Twitch account: neither blocked users nor "this message is from me".
///
/// @returns The message and its highlight, which wasn't triggered yet. The
///          message is null if it's ignored.
std::pair<MessagePtrMut, HighlightAlert> makeChatMessage(
    const ChatItem &item, Channel *channel, const ChannelEmotes &emotes);

}  // namespace youtube
}  // namespace chatterino
