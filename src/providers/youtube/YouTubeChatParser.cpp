// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/youtube/YouTubeChatParser.hpp"

#include "common/Literals.hpp"
#include "common/QLogging.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

#include <initializer_list>

namespace {

using namespace chatterino;
using namespace chatterino::youtube;
using namespace literals;

QJsonValue at(QJsonValue value, std::initializer_list<QLatin1String> path)
{
    for (const auto key : path)
    {
        value = value.toObject().value(key);
    }
    return value;
}

/// Text is `{simpleText}`, `{runs: [{text}]}` or (in newer parts) `{content}`
QString plainText(const QJsonValue &value)
{
    const auto obj = value.toObject();
    if (const auto text = obj["simpleText"_L1]; text.isString())
    {
        return text.toString();
    }
    if (const auto text = obj["content"_L1]; text.isString())
    {
        return text.toString();
    }

    QString joined;
    for (const auto run : obj["runs"_L1].toArray())
    {
        joined += run["text"_L1].toString();
        joined += at(run, {"emoji"_L1, "emojiId"_L1}).toString();
    }
    return joined;
}

/// The largest version of an image, `{thumbnails: [{url}]}`
QString imageUrl(const QJsonValue &image)
{
    auto url = image["thumbnails"_L1].toArray().last()["url"_L1].toString();
    if (url.startsWith("//"_L1))
    {
        url.prepend("https:"_L1);
    }
    // These are fetched, so only take images from Google
    const auto host = QUrl(url).host();
    for (const auto allowed : {".ggpht.com"_L1, ".googleusercontent.com"_L1,
                               ".ytimg.com"_L1, ".gstatic.com"_L1})
    {
        if (url.startsWith("https://"_L1) && host.endsWith(allowed))
        {
            return url;
        }
    }
    return {};
}

QDateTime parseTimestamp(const QJsonValue &usec)
{
    bool ok = false;
    const auto value = usec.toString().toLongLong(&ok);
    if (!ok || value <= 0)
    {
        return QDateTime::currentDateTime();
    }
    return QDateTime::fromMSecsSinceEpoch(value / 1000);
}

QColor parseColor(const QJsonValue &argb)
{
    if (!argb.isDouble())
    {
        return {};
    }
    auto color =
        QColor::fromRgba(static_cast<QRgb>(argb.toInteger() & 0xffffffff));
    color.setAlpha(255);
    return color;
}

QString parseLink(const QJsonValue &endpoint)
{
    auto link = at(endpoint, {"urlEndpoint"_L1, "url"_L1}).toString();
    if (link.isEmpty())
    {
        // Links to other parts of YouTube
        link = at(endpoint,
                  {"commandMetadata"_L1, "webCommandMetadata"_L1, "url"_L1})
                   .toString();
    }
    if (link.startsWith(u'/'))
    {
        link.prepend("https://www.youtube.com"_L1);
    }

    const QUrl url(link);
    if (url.path() == u"/redirect" && url.host().endsWith("youtube.com"_L1))
    {
        // External links go through YouTube, which shows a warning page
        const auto target =
            QUrlQuery(url).queryItemValue(u"q"_s, QUrl::FullyDecoded);
        if (!target.isEmpty())
        {
            link = target;
        }
    }

    const auto scheme = QUrl(link).scheme();
    if (scheme != u"https" && scheme != u"http")
    {
        return {};
    }
    return link;
}

std::vector<Run> parseRuns(const QJsonValue &message)
{
    std::vector<Run> runs;
    for (const auto value : message["runs"_L1].toArray())
    {
        const auto emoji = value["emoji"_L1];
        if (!emoji.isObject())
        {
            Run run{.text = value["text"_L1].toString()};
            if (run.text.isEmpty())
            {
                continue;
            }
            if (!run.text.startsWith(u'#'))  // hashtags link to a search
            {
                run.link = parseLink(value["navigationEndpoint"_L1]);
            }
            runs.push_back(std::move(run));
            continue;
        }

        Run run;
        if (emoji["isCustomEmoji"_L1].toBool())
        {
            run.text = emoji["shortcuts"_L1][0].toString();
            run.emojiUrl = imageUrl(emoji["image"_L1]);
        }
        else
        {
            run.text = emoji["emojiId"_L1].toString();
        }
        if (run.text.isEmpty())
        {
            run.text = at(emoji, {"image"_L1, "accessibility"_L1,
                                  "accessibilityData"_L1, "label"_L1})
                           .toString();
        }
        if (!run.text.isEmpty())
        {
            runs.push_back(std::move(run));
        }
    }
    return runs;
}

Author parseAuthor(const QJsonValue &renderer, const QString &channelID)
{
    Author author{
        .channelID = channelID,
        .displayName = plainText(renderer["authorName"_L1]).trimmed(),
        .avatarUrl = imageUrl(renderer["authorPhoto"_L1]),
    };

    if (author.displayName.isEmpty())
    {
        author.displayName = channelID;
    }
    // Everything that works with logins expects a name without spaces
    if (author.displayName.startsWith(u'@') && author.displayName.size() > 1)
    {
        author.displayName.remove(0, 1);
        author.login = author.displayName;
    }
    else
    {
        author.login = channelID;
    }

    for (const auto value : renderer["authorBadges"_L1].toArray())
    {
        const auto badge = value["liveChatAuthorBadgeRenderer"_L1];
        const auto icon = at(badge, {"icon"_L1, "iconType"_L1}).toString();
        if (icon == u"OWNER")
        {
            author.isOwner = true;
        }
        else if (icon == u"MODERATOR")
        {
            author.isModerator = true;
        }
        else if (icon == u"VERIFIED")
        {
            author.isVerified = true;
        }
        else if (badge["customThumbnail"_L1].isObject())
        {
            author.memberBadgeUrl = imageUrl(badge["customThumbnail"_L1]);
            author.memberBadgeTooltip = badge["tooltip"_L1].toString();
        }
    }
    return author;
}

std::optional<ChatItem> parseItem(const QJsonValue &item)
{
    using Kind = ChatItem::Kind;

    const auto type = item.toObject().keys().value(0);
    const auto renderer = item[type];

    ChatItem parsed{
        .id = renderer["id"_L1].toString(),
        .timestamp = parseTimestamp(renderer["timestampUsec"_L1]),
        .author = parseAuthor(
            renderer, renderer["authorExternalChannelId"_L1].toString()),
        .runs = parseRuns(renderer["message"_L1]),
    };

    if (type == u"liveChatTextMessageRenderer")
    {
        if (parsed.runs.empty())
        {
            return std::nullopt;
        }
    }
    else if (type == u"liveChatPaidMessageRenderer")
    {
        parsed.kind = Kind::Paid;
        parsed.eventText = plainText(renderer["purchaseAmountText"_L1]);
        parsed.eventColor = parseColor(renderer["bodyBackgroundColor"_L1]);
    }
    else if (type == u"liveChatPaidStickerRenderer")
    {
        parsed.kind = Kind::Paid;
        parsed.eventText = plainText(renderer["purchaseAmountText"_L1]);
        parsed.eventColor = parseColor(renderer["backgroundColor"_L1]);
        const auto sticker = renderer["sticker"_L1];
        const auto label = at(sticker, {"accessibility"_L1,
                                        "accessibilityData"_L1, "label"_L1})
                               .toString();
        parsed.runs = {{
            .text = label.isEmpty() ? u"Super Sticker"_s : label,
            .emojiUrl = imageUrl(sticker),
        }};
    }
    else if (type == u"liveChatMembershipItemRenderer")
    {
        parsed.kind = Kind::Membership;
        // Milestones have "Member for 6 months" here, new members only have
        // the subtext.
        parsed.eventText = plainText(renderer["headerPrimaryText"_L1]);
        if (parsed.eventText.isEmpty())
        {
            parsed.eventText = plainText(renderer["headerSubtext"_L1]);
        }
    }
    else if (type == u"liveChatSponsorshipsGiftPurchaseAnnouncementRenderer")
    {
        parsed.kind = Kind::Gift;
        const auto header = at(
            renderer, {"header"_L1, "liveChatSponsorshipsHeaderRenderer"_L1});
        parsed.author = parseAuthor(header, parsed.author.channelID);
        parsed.eventText = plainText(header["primaryText"_L1]);
    }
    else if (type == u"giftMessageViewModel")
    {
        parsed.kind = Kind::Gift;
        parsed.eventText = plainText(renderer["text"_L1]);
    }
    else
    {
        // Not shown on purpose:
        // - liveChatPlaceholderItemRenderer: gets replaced if it's approved
        // - liveChatViewerEngagementMessageRenderer: "Welcome to live chat!"
        // - liveChatSponsorshipsGiftRedemptionAnnouncementRenderer: one for
        //   every recipient of a gift, the purchase has the total
        qCDebug(chatterinoYouTube) << "Skipping chat item" << type;
        return std::nullopt;
    }

    if (parsed.id.isEmpty() ||
        (parsed.kind != Kind::Text && parsed.eventText.isEmpty()))
    {
        qCDebug(chatterinoYouTube) << "Chat item is missing data" << type;
        return std::nullopt;
    }
    return parsed;
}

void parseAction(const QJsonValue &action, std::vector<ChatEvent> &events)
{
    using Kind = ChatEvent::Kind;

    const auto root = action.toObject();
    if (const auto it = root.find("addChatItemAction"_L1); it != root.end())
    {
        if (auto item = parseItem(it.value()["item"_L1]))
        {
            events.push_back({.kind = Kind::Add, .item = *std::move(item)});
        }
        return;
    }
    if (const auto it = root.find("replaceChatItemAction"_L1); it != root.end())
    {
        if (auto item = parseItem(it.value()["replacementItem"_L1]))
        {
            events.push_back({
                .kind = Kind::Replace,
                .item = *std::move(item),
                .targetID = it.value()["targetItemId"_L1].toString(),
            });
        }
        return;
    }
    for (const auto key :
         {"removeChatItemAction"_L1, "markChatItemAsDeletedAction"_L1})
    {
        const auto target = root[key]["targetItemId"_L1].toString();
        if (!target.isEmpty())
        {
            events.push_back(
                {.kind = Kind::DeleteMessage, .item = {}, .targetID = target});
            return;
        }
    }
    for (const auto key : {"removeChatItemByAuthorAction"_L1,
                           "markChatItemsByAuthorAsDeletedAction"_L1})
    {
        const auto target = root[key]["externalChannelId"_L1].toString();
        if (!target.isEmpty())
        {
            events.push_back(
                {.kind = Kind::DeleteAuthor, .item = {}, .targetID = target});
            return;
        }
    }
}

QString parseContinuation(const QJsonValue &continuation)
{
    // Replays of finished streams have `liveChatReplayContinuationData`, which
    // isn't in this list, so they count as ended.
    for (const auto key :
         {"invalidationContinuationData"_L1, "timedContinuationData"_L1,
          "reloadContinuationData"_L1})
    {
        const auto token = continuation[key]["continuation"_L1].toString();
        if (!token.isEmpty())
        {
            return token;
        }
    }
    return {};
}

/// Reads the JSON object that follows `marker` in the page
QJsonObject embeddedJson(const QByteArray &html, QByteArrayView marker)
{
    const auto markerPos = html.indexOf(marker);
    if (markerPos < 0)
    {
        return {};
    }
    const auto begin = html.indexOf('{', markerPos + marker.size());
    if (begin < 0)
    {
        return {};
    }

    // Find the matching brace. The object is followed by more JavaScript.
    int depth = 0;
    bool inString = false;
    for (auto i = begin; i < html.size(); i++)
    {
        const char c = html[i];
        if (inString)
        {
            if (c == '\\')
            {
                i++;
            }
            else if (c == '"')
            {
                inString = false;
            }
        }
        else if (c == '"')
        {
            inString = true;
        }
        else if (c == '{')
        {
            depth++;
        }
        else if (c == '}' && --depth == 0)
        {
            return QJsonDocument::fromJson(html.mid(begin, i - begin + 1))
                .object();
        }
    }
    return {};
}

}  // namespace

namespace chatterino::youtube {

ChatPage parseChatPage(const QByteArray &html)
{
    ChatPage page;

    static const QRegularExpression versionRegex(
        uR"re("INNERTUBE_CLIENT_VERSION":"([\d.]+)")re"_s);
    page.clientVersion =
        versionRegex.match(QString::fromUtf8(html)).captured(1);

    const auto data = embeddedJson(html, "window[\"ytInitialData\"] =");
    const auto contents = data["contents"_L1];
    const auto chat = contents["liveChatRenderer"_L1];
    if (!chat.isObject())
    {
        page.unavailableReason =
            plainText(at(contents, {"messageRenderer"_L1, "text"_L1}));
        return page;
    }

    // Finished streams also have the menu, so check this first
    page.continuation = parseContinuation(chat["continuations"_L1][0]);
    if (page.continuation.isEmpty())
    {
        return page;
    }

    // The page starts with "Top chat", which hides some messages. The second
    // entry of the menu has all of them.
    const auto modes =
        at(chat, {"header"_L1, "liveChatHeaderRenderer"_L1, "viewSelector"_L1,
                  "sortFilterSubMenuRenderer"_L1, "subMenuItems"_L1})
            .toArray();
    const auto allMessages = parseContinuation(modes.at(1)["continuation"_L1]);
    if (!allMessages.isEmpty())
    {
        page.continuation = allMessages;
    }
    else
    {
        qCWarning(chatterinoYouTube)
            << "Couldn't find the chat with all messages, using the default";
    }
    return page;
}

ChatUpdate parseChatUpdate(const QJsonObject &root)
{
    ChatUpdate update;
    const auto chat =
        at(root, {"continuationContents"_L1, "liveChatContinuation"_L1});
    update.continuation = parseContinuation(chat["continuations"_L1][0]);
    for (const auto action : chat["actions"_L1].toArray())
    {
        parseAction(action, update.events);
    }
    return update;
}

std::optional<VideoInfo> parseVideoInfo(const QJsonObject &root)
{
    const auto details = root["videoDetails"_L1];
    if (!details.isObject())
    {
        return std::nullopt;
    }

    const auto broadcast =
        at(root, {"microformat"_L1, "playerMicroformatRenderer"_L1,
                  "liveBroadcastDetails"_L1});
    return VideoInfo{
        .videoID = details["videoId"_L1].toString(),
        .title = details["title"_L1].toString(),
        .channelID = details["channelId"_L1].toString(),
        .channelName = details["author"_L1].toString(),
        .isLive = details["isLive"_L1].toBool(),
        .isUpcoming = details["isUpcoming"_L1].toBool(),
        .startedAt = QDateTime::fromString(
            broadcast["startTimestamp"_L1].toString(), Qt::ISODate),
    };
}

ResolvedUrl parseResolvedUrl(const QJsonObject &root)
{
    const auto endpoint = root["endpoint"_L1];
    return {
        .videoID = at(endpoint, {"watchEndpoint"_L1, "videoId"_L1}).toString(),
        .channelID =
            at(endpoint, {"browseEndpoint"_L1, "browseId"_L1}).toString(),
    };
}

}  // namespace chatterino::youtube
