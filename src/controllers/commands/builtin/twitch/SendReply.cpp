// SPDX-FileCopyrightText: 2023 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/commands/builtin/twitch/SendReply.hpp"

#include "controllers/commands/CommandContext.hpp"
#include "messages/Message.hpp"
#include "messages/MessageThread.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "util/Twitch.hpp"

#include <ranges>
#include <tuple>

namespace chatterino::commands {

QString sendReply(const CommandContext &ctx)
{
    if (ctx.channel == nullptr)
    {
        return "";
    }

    if (ctx.twitchChannel == nullptr)
    {
        ctx.channel->addSystemMessage(
            "The /reply command only works in Twitch channels.");
        return "";
    }

    if (ctx.words.size() < 3)
    {
        ctx.channel->addSystemMessage("Usage: /reply <username> <message>");
        return "";
    }

    QString username = ctx.words[1];
    stripChannelName(username);

    const auto candidates = ctx.twitchChannel->findUserCandidates(username);
    for (const auto &msg : candidates | std::views::reverse)
    {
        if (msg->loginName.compare(username, Qt::CaseInsensitive) == 0)
        {
            // found most recent message by user
            if (msg->replyThread == nullptr)
            {
                // Prepare a thread if there is none. Replacing an existing one
                // would split its replies.
                std::ignore = ctx.twitchChannel->getOrCreateThread(msg);
            }

            QString reply = ctx.words.mid(2).join(" ");
            ctx.twitchChannel->sendReply(reply, msg->id);
            return "";
        }
    }

    ctx.channel->addSystemMessage("A message from that user wasn't found.");

    return "";
}

}  // namespace chatterino::commands
