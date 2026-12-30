// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/youtube/YouTubeMessageBuilder.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "common/LinkParser.hpp"
#include "common/Literals.hpp"
#include "controllers/emotes/EmoteController.hpp"
#include "controllers/highlights/HighlightController.hpp"
#include "controllers/ignores/IgnoreController.hpp"
#include "controllers/ignores/IgnorePhrase.hpp"
#include "controllers/userdata/UserDataController.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "messages/Message.hpp"
#include "messages/MessageContentPool.hpp"
#include "messages/MessageElement.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/emoji/Emojis.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/twitch/TwitchBadge.hpp"
#include "providers/twitch/TwitchBadges.hpp"
#include "providers/twitch/TwitchIrc.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"

#include <QRegularExpression>
#include <QStringBuilder>

#include <mutex>
#include <unordered_map>
#include <variant>

namespace {

using namespace chatterino;
using namespace chatterino::youtube;
using namespace literals;

/// Size of YouTube's emojis in chat, like other emotes
constexpr int EMOJI_SIZE = 28;
constexpr int BADGE_SIZE = 18;

struct Token {
    enum class Kind : std::uint8_t {
        Word,
        Link,
        Emoji,
    };

    Kind kind = Kind::Word;
    QString text;
    QString emojiUrl;
    bool spaceAfter = false;
};

/// Splits the message into words. Whitespace between words can be in either of
/// two runs, or there might be none (e.g. between two emojis).
std::vector<Token> tokenize(const std::vector<Run> &runs)
{
    std::vector<Token> tokens;
    for (const auto &run : runs)
    {
        if (!run.emojiUrl.isEmpty())
        {
            tokens.push_back({
                .kind = Token::Kind::Emoji,
                .text = run.text,
                .emojiUrl = run.emojiUrl,
            });
            continue;
        }
        if (!run.link.isEmpty())
        {
            // The text is cut off for long links
            tokens.push_back({.kind = Token::Kind::Link, .text = run.link});
            continue;
        }

        qsizetype wordStart = 0;
        for (qsizetype i = 0; i <= run.text.size(); i++)
        {
            const bool isSpace = i < run.text.size() && run.text[i].isSpace();
            if (i < run.text.size() && !isSpace)
            {
                continue;
            }
            if (i > wordStart)
            {
                tokens.push_back(
                    {.text = run.text.sliced(wordStart, i - wordStart)});
            }
            if (isSpace && !tokens.empty())
            {
                tokens.back().spaceAfter = true;
            }
            wordStart = i + 1;
        }
    }
    if (!tokens.empty())
    {
        tokens.back().spaceAfter = true;
    }
    return tokens;
}

/// Image links end in "=w48-h48-c-k-nd" or "=s32-c-k". Google scales images to
/// any size.
QString resizedImage(const QString &url, int size)
{
    static const QRegularExpression regex(u"=[wsh]\\d+[^/=]*$"_s);
    QString resized = url;
    resized.replace(regex, QString("=w%1-h%1-c-k-nd").arg(size));
    return resized;
}

EmotePtr makeImageEmote(const QString &url, const QString &name,
                        const QString &tooltip, int size)
{
    // The same emojis and badges are used by many messages
    static std::unordered_map<EmoteId, std::weak_ptr<const Emote>> cache;
    static std::mutex mutex;

    auto image = [&](int factor) {
        return Image::fromUrl({resizedImage(url, size * factor)}, 1.0 / factor,
                              {size * factor, size * factor});
    };
    return cachedOrMakeEmotePtr(
        Emote{
            .name = EmoteName{name},
            .images = ImageSet{image(1), image(2), image(4)},
            .tooltip = Tooltip{tooltip},
            .homePage = Url{},
        },
        cache, mutex, EmoteId{url});
}

EmotePtr findEmote(const ChannelEmotes &channel, EmoteNameView name)
{
    // Same order as for Twitch
    for (const auto &map : {channel.ffz, channel.bttv, channel.seventv})
    {
        if (!map)
        {
            continue;
        }
        if (const auto it = map->find(name); it != map->end())
        {
            return it->second;
        }
    }
    if (const auto emote = getApp()->getFfzEmotes()->emote(name))
    {
        return *emote;
    }
    if (const auto emote = getApp()->getBttvEmotes()->emote(name))
    {
        return *emote;
    }
    if (const auto emote = getApp()->getSeventvEmotes()->globalEmote(name))
    {
        return *emote;
    }
    return {};
}

/// Appends an emote, or puts it on top of the previous one if it's zero-width
void appendEmote(MessageBuilder &builder, const EmotePtr &emote)
{
    auto &elements = builder->elements;
    if (emote->zeroWidth && getSettings()->enableZeroWidthEmotes &&
        !elements.empty())
    {
        auto *back = elements.back().get();
        if (auto *layered = dynamic_cast<LayeredEmoteElement *>(back))
        {
            layered->addEmoteLayer({emote, MessageElementFlag::Emote});
            return;
        }
        if (auto *base = dynamic_cast<EmoteElement *>(back))
        {
            const auto flags = base->getFlags();
            std::vector<LayeredEmoteElement::Emote> layers{
                {base->getEmote(), flags},
                {emote, MessageElementFlag::Emote},
            };
            elements.pop_back();
            builder.emplace<LayeredEmoteElement>(
                std::move(layers), flags | MessageElementFlag::Emote);
            return;
        }
    }
    builder.emplace<EmoteElement>(emote, MessageElementFlag::Emote);
}

/// The caller sets the trailing space of the last element
void appendWord(MessageBuilder &builder, const QString &word, bool spaceAfter,
                const ChannelEmotes &emotes)
{
    if (const auto emote = findEmote(emotes, EmoteNameView{word}))
    {
        appendEmote(builder, emote);
        return;
    }

    if (const auto link = linkparser::parse(word))
    {
        builder.addLink(*link, word);
        return;
    }

    // Unlike Twitch's logins, handles can contain dots and dashes
    static const QRegularExpression mentionRegex(
        uR"(^(@([\p{L}\p{M}\p{N}_.·-]*[\p{L}\p{M}\p{N}_-]))([.,!?;:]*)$)"_s,
        QRegularExpression::UseUnicodePropertiesOption);
    if (word.startsWith(u'@'))
    {
        if (const auto match = mentionRegex.match(word); match.hasMatch())
        {
            builder
                .emplace<MentionElement>(match.captured(1), match.captured(2),
                                         MessageColor(MessageColor::Text),
                                         MessageColor(MessageColor::Text))
                ->setTrailingSpace(match.capturedLength(3) == 0);
            if (match.capturedLength(3) != 0)
            {
                builder.emplace<TextElement>(match.captured(3),
                                             MessageElementFlag::Text);
            }
            return;
        }
    }

    const auto parts =
        getApp()->getEmotes()->getEmojis()->parse(QStringView(word));
    for (size_t i = 0; i < parts.size(); i++)
    {
        if (const auto *emoji = std::get_if<EmotePtr>(&parts[i]))
        {
            builder.emplace<EmoteElement>(*emoji, MessageElementFlag::EmojiAll)
                ->setTrailingSpace(false);
            continue;
        }

        const auto text = std::get<QStringView>(parts[i]).toString();
        if (spaceAfter && i + 1 == parts.size())
        {
            builder.appendOrEmplaceText(text, MessageColor::Text);
            continue;
        }
        // This needs its own element, because the trailing space applies to all
        // words of an element.
        builder.emplace<TextElement>(text, MessageElementFlag::Text)
            ->setTrailingSpace(false);
    }
}

void appendRuns(MessageBuilder &builder, const std::vector<Run> &runs,
                const ChannelEmotes &emotes)
{
    for (const auto &token : tokenize(runs))
    {
        switch (token.kind)
        {
            case Token::Kind::Emoji:
                builder.emplace<EmoteElement>(
                    makeImageEmote(token.emojiUrl, token.text, token.text,
                                   EMOJI_SIZE),
                    MessageElementFlag::Emote);
                break;
            case Token::Kind::Link:
                if (const auto link = linkparser::parse(token.text))
                {
                    builder.addLink(*link, token.text);
                }
                else
                {
                    builder.emplace<TextElement>(token.text,
                                                 MessageElementFlag::Text);
                }
                break;
            case Token::Kind::Word:
                appendWord(builder, token.text, token.spaceAfter, emotes);
                break;
        }
        builder->elements.back()->setTrailingSpace(token.spaceAfter);
    }
}

void appendBadges(MessageBuilder &builder, const Author &author)
{
    // Chatterino ships Twitch's badges, and they mean the same on YouTube
    const auto append = [&](const QString &name, const QString &tooltip,
                            MessageElementFlag flag) {
        builder->twitchBadges.emplace_back(name, u"1"_s);
        if (const auto badge = getApp()->getTwitchBadges()->badge(name))
        {
            builder.emplace<BadgeElement>(*badge, flag)->setTooltip(tooltip);
        }
    };
    if (author.isOwner)
    {
        append(u"broadcaster"_s, u"Channel owner"_s,
               MessageElementFlag::BadgeChannelAuthority);
    }
    if (author.isModerator)
    {
        append(u"moderator"_s, u"Moderator"_s,
               MessageElementFlag::BadgeChannelAuthority);
    }
    if (author.isVerified)
    {
        append(u"partner"_s, u"Verified"_s, MessageElementFlag::BadgeVanity);
    }
    if (!author.memberBadgeUrl.isEmpty())
    {
        builder->twitchBadges.emplace_back(u"subscriber"_s, u"1"_s);
        builder
            .emplace<BadgeElement>(
                makeImageEmote(author.memberBadgeUrl, {},
                               author.memberBadgeTooltip, BADGE_SIZE),
                MessageElementFlag::BadgeSubscription)
            ->setTooltip(author.memberBadgeTooltip);
    }
}

QColor usernameColor(const Author &author)
{
    if (const auto user = getApp()->getUserData()->getUser(author.channelID);
        user && user->color)
    {
        return *user->color;
    }
    if (getSettings()->colorizeNicknames)
    {
        // YouTube doesn't have name colors
        return getRandomColor(author.channelID);
    }
    return {153, 153, 153};
}

HighlightAlert applyHighlights(MessageBuilder &builder, const QString &content,
                               Channel *channel)
{
    if (getSettings()->isBlacklistedUser(builder->loginName))
    {
        return {};
    }

    const MessageParseArgs args;
    const auto [highlighted, result] = getApp()->getHighlights()->check({
        .args = args,
        .twitchBadges = builder->twitchBadges,
        .senderName = builder->loginName,
        .originalMessage = content,
        .messageFlags = builder->flags,
        .self = false,
        .runContext =
            filters::RunContext{
                .message = builder.message(),
                .channel = channel,
            },
    });
    if (!highlighted)
    {
        return {};
    }

    builder->flags.set(MessageFlag::Highlighted);
    builder->highlightColor = result.color;
    if (result.showInMentions)
    {
        // This only affects how the tab is highlighted. The message isn't added
        // to /mentions, where everything assumes it's from Twitch.
        builder->flags.set(MessageFlag::ShowInMentions);
    }

    const auto ignored = checkIgnoredHighlights(content);
    if (ignored.suppressMentions)
    {
        builder->flags.set(MessageFlag::DoNotShowInMentions);
    }
    if (ignored.suppressHighlight)
    {
        builder->flags.set(MessageFlag::DisableHighlightColor);
    }

    return {
        .sound = result.sound,
        .windowAlert = result.alert,
    };
}

}  // namespace

namespace chatterino::youtube {

std::pair<MessagePtrMut, HighlightAlert> makeChatMessage(
    const ChatItem &item, Channel *channel, const ChannelEmotes &emotes)
{
    using Kind = ChatItem::Kind;

    const auto &author = item.author;

    auto runs = item.runs;
    QString text;
    for (const auto &run : runs)
    {
        text += run.link.isEmpty() ? run.text : run.link;
    }

    // Empty user IDs and logins, so that this doesn't apply the list of blocked
    // Twitch users
    if (isIgnoredMessage({
            .message = text,
            .twitchUserID = {},
            .twitchUserLogin = {},
            .isMod = false,
            .isBroadcaster = false,
            .statsChannel = channel->getName(),
            .statsSender = author.login,
        }))
    {
        return {};
    }

    {
        const auto phrases = getSettings()->ignoredMessages.readOnly();
        text.clear();
        for (auto &run : runs)
        {
            if (run.link.isEmpty() && run.emojiUrl.isEmpty())
            {
                std::vector<TwitchSpecialOccurrence> noEmotes;
                processIgnorePhrases(*phrases, run.text, noEmotes);
            }
            text += run.link.isEmpty() ? run.text : run.link;
        }
    }

    MessageBuilder builder;
    builder->id = item.id;
    builder->timestamp = item.timestamp;
    builder->channelName = channel->getName();
    builder->userID = author.channelID;
    builder->loginName = author.login;
    builder->displayName = author.displayName;
    builder->usernameColor = usernameColor(author);
    builder->flags.set(MessageFlag::Collapsed);

    QString event;
    switch (item.kind)
    {
        case Kind::Text:
            break;
        case Kind::Paid:
            event = u"[Super Chat] " % item.eventText;
            builder->flags.set(MessageFlag::CheerMessage);
            break;
        case Kind::Membership:
        case Kind::Gift:
            event = item.eventText;
            builder->flags.set(MessageFlag::Subscription);
            break;
    }

    builder
        .emplace<TextElement>(u'#' % channel->getName(),
                              MessageElementFlag::ChannelName,
                              MessageColor::System)
        ->setLink({Link::JumpToChannel, channel->getName()});
    builder.emplace<TimestampElement>(builder->timestamp.time());

    if (item.kind == Kind::Paid)
    {
        builder.emplace<TextElement>(item.eventText, MessageElementFlag::Text,
                                     MessageColor::Text,
                                     FontStyle::ChatMediumBold);
    }

    appendBadges(builder, author);

    auto name = author.displayName;
    if (const auto nickname = getSettings()->matchNickname(name))
    {
        name = *nickname;
    }
    const bool hasEventText =
        item.kind == Kind::Membership || item.kind == Kind::Gift;
    builder
        .emplace<TextElement>(hasEventText ? name : QString(name % u':'),
                              MessageElementFlag::Username,
                              MessageColor(builder->usernameColor),
                              FontStyle::ChatMediumBold)
        ->setLink({Link::UserInfo, author.login});

    if (hasEventText)
    {
        builder.emplace<TextElement>(
            runs.empty() ? item.eventText : QString(item.eventText % u':'),
            MessageElementFlag::Text, MessageColor::System);
    }
    appendRuns(builder, runs, emotes);

    builder->messageText = event.isEmpty()  ? text
                           : text.isEmpty() ? event
                                            : QString(event % u' ' % text);
    builder->searchText =
        name % u' ' % author.login % u": " % builder->messageText;

    auto alert = applyHighlights(builder, builder->messageText, channel);

    // Super Chats have a color on YouTube, too
    if (item.eventColor.isValid() &&
        !builder->flags.has(MessageFlag::Highlighted))
    {
        auto color = item.eventColor;
        color.setAlpha(100);
        builder->flags.set(MessageFlag::Highlighted);
        builder->highlightColor = std::make_shared<QColor>(color);
    }

    MessageContentPool::global().shareMessageContent(builder.message());
    builder->elements.shrink_to_fit();

    return {builder.release(), alert};
}

}  // namespace chatterino::youtube
