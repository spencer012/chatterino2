// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/Literals.hpp"
#include "common/WindowDescriptors.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/highlights/HighlightController.hpp"
#include "controllers/highlights/types/AnyHighlight.hpp"  // IWYU pragma: keep
#include "controllers/highlights/types/MessageHighlight.hpp"
#include "controllers/ignores/IgnorePhrase.hpp"
#include "controllers/sound/NullBackend.hpp"
#include "messages/Emote.hpp"
#include "messages/Message.hpp"
#include "messages/MessageElement.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/EmoteController.hpp"
#include "mocks/LinkResolver.hpp"
#include "mocks/Logging.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "mocks/UserData.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/twitch/TwitchBadges.hpp"
#include "providers/youtube/YouTubeChannel.hpp"
#include "providers/youtube/YouTubeChatParser.hpp"
#include "providers/youtube/YouTubeMessageBuilder.hpp"
#include "providers/youtube/YouTubeSource.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"

#include <QJsonDocument>
#include <QJsonObject>

using namespace chatterino;
using namespace chatterino::youtube;
using namespace literals;

using Kind = YouTubeSource::Kind;

namespace {

class MockApplication : public mock::BaseApplication
{
public:
    MockApplication()
        : highlights(this->settings, &this->accounts)
        , windows(this->args_, this->paths_, this->settings, this->theme,
                  this->fonts)
    {
    }

    EmoteController *getEmotes() override
    {
        return &this->emotes;
    }
    IUserDataController *getUserData() override
    {
        return &this->userData;
    }
    AccountController *getAccounts() override
    {
        return &this->accounts;
    }
    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }
    HighlightController *getHighlights() override
    {
        return &this->highlights;
    }
    BttvEmotes *getBttvEmotes() override
    {
        return &this->bttvEmotes;
    }
    FfzEmotes *getFfzEmotes() override
    {
        return &this->ffzEmotes;
    }
    SeventvEmotes *getSeventvEmotes() override
    {
        return &this->seventvEmotes;
    }
    ILogging *getChatLogger() override
    {
        return &this->logging;
    }
    TwitchBadges *getTwitchBadges() override
    {
        return &this->twitchBadges;
    }
    ILinkResolver *getLinkResolver() override
    {
        return &this->linkResolver;
    }
    ISoundController *getSound() override
    {
        return &this->sound;
    }
    WindowManager *getWindows() override
    {
        return &this->windows;
    }

    mock::EmptyLogging logging;
    AccountController accounts;
    mock::EmoteController emotes;
    mock::UserDataController userData;
    mock::MockTwitchIrcServer twitch;
    HighlightController highlights;
    BttvEmotes bttvEmotes;
    FfzEmotes ffzEmotes;
    SeventvEmotes seventvEmotes;
    TwitchBadges twitchBadges;
    mock::EmptyLinkResolver linkResolver;
    NullBackend sound;
    WindowManager windows;
};

QJsonObject json(const char *text)
{
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(text, &error);
    EXPECT_EQ(error.error, QJsonParseError::NoError) << error.errorString();
    return doc.object();
}

/// Parses a response with the given actions
ChatUpdate update(const QByteArray &actions)
{
    return parseChatUpdate(json(
        R"({"continuationContents": {"liveChatContinuation": {
            "continuations": [{"invalidationContinuationData":
                {"timeoutMs": 10000, "continuation": "next"}}],
            "actions": [)" +
        actions + "]}}}"));
}

ChatItem textItem(const QString &id, const QString &login, const QString &text)
{
    return {
        .kind = ChatItem::Kind::Text,
        .id = id,
        .timestamp = QDateTime::fromMSecsSinceEpoch(1'700'000'000'000),
        .author =
            {
                .channelID = u"UC-" % login,
                .login = login,
                .displayName = login,
            },
        .runs = {{.text = text}},
    };
}

ChatEvent add(const QString &id, const QString &login, const QString &text)
{
    return {
        .kind = ChatEvent::Kind::Add,
        .item = textItem(id, login, text),
        .targetID = {},
    };
}

ChatEvent change(ChatEvent::Kind kind, const QString &targetID,
                 ChatItem item = {})
{
    return {.kind = kind, .item = std::move(item), .targetID = targetID};
}

QStringList texts(Channel &channel)
{
    QStringList result;
    for (const auto &message : channel.getMessageSnapshot())
    {
        result.append(message->messageText);
    }
    return result;
}

const YouTubeSource SOURCE{.kind = Kind::Handle, .value = "streamer"};

}  // namespace

TEST(YouTubeSource, UserInput)
{
    const QString id = "UCabcdefghijklmnopqrstuv";
    struct Case {
        QString input;
        std::optional<YouTubeSource> expected;
    };
    const auto handle = YouTubeSource{Kind::Handle, "some.name-1"};
    const auto channel = YouTubeSource{Kind::ChannelID, id};
    const auto video = YouTubeSource{Kind::Video, "a-B_c1234567"};
    const std::vector<Case> cases{
        {"@Some.Name-1", handle},
        {"some.name-1", handle},
        {" @some.name-1/live ", handle},
        {"https://www.youtube.com/@Some.Name-1/streams", handle},
        {"youtube.com/@some.name-1", handle},
        {id, channel},
        {"https://youtube.com/channel/" + id + "/live", channel},
        {"https://www.youtube.com/watch?v=a-B_c123456&t=5",
         YouTubeSource{Kind::Video, "a-B_c123456"}},
        {"https://youtu.be/a-B_c123456?si=x",
         YouTubeSource{Kind::Video, "a-B_c123456"}},
        {"https://www.youtube.com/live/a-B_c123456",
         YouTubeSource{Kind::Video, "a-B_c123456"}},
        {"https://studio.youtube.com/live_chat?is_popout=1&v=a-B_c123456",
         YouTubeSource{Kind::Video, "a-B_c123456"}},
        {"https://youtu.be/" + video.value, std::nullopt},  // too long
        {"", std::nullopt},
        {"@", std::nullopt},
        {"two words", std::nullopt},
        {"@../../etc", std::nullopt},
        {"https://www.twitch.tv/forsen", std::nullopt},
        {"https://notyoutube.com/@name", std::nullopt},
    };
    for (const auto &c : cases)
    {
        EXPECT_EQ(YouTubeSource::fromUserInput(c.input), c.expected) << c.input;
    }
}

TEST(YouTubeSource, ChannelNames)
{
    for (const auto &source : {
             YouTubeSource{Kind::Handle, "some.name-1"},
             YouTubeSource{Kind::ChannelID, "UCabcdefghijklmnopqrstuv"},
             YouTubeSource{Kind::Video, "a-B_c123456"},
         })
    {
        const auto name = source.channelName();
        EXPECT_TRUE(isYouTubeChannelName(name));
        EXPECT_EQ(YouTubeSource::fromChannelName(name), source);
        EXPECT_EQ(YouTubeSource::fromUserInput(source.userInput()), source);
    }

    // Twitch channels and special channels
    for (const auto *name : {"forsen", "yt_video", "/mentions", ""})
    {
        EXPECT_FALSE(isYouTubeChannelName(QString(name)));
        EXPECT_EQ(YouTubeSource::fromChannelName(name), std::nullopt);
    }
}

TEST(YouTubeChatParser, TextMessage)
{
    const auto result = update(R"json({"addChatItemAction": {"item": {
        "liveChatTextMessageRenderer": {
            "id": "id1",
            "timestampUsec": "1700000000123456",
            "authorName": {"simpleText": "@some.user"},
            "authorExternalChannelId": "UC1",
            "authorPhoto": {"thumbnails": [
                {"url": "https://yt4.ggpht.com/a=s32"},
                {"url": "https://yt4.ggpht.com/a=s64"}]},
            "authorBadges": [
                {"liveChatAuthorBadgeRenderer":
                    {"icon": {"iconType": "MODERATOR"}}},
                {"liveChatAuthorBadgeRenderer": {
                    "tooltip": "Member (6 months)",
                    "customThumbnail": {"thumbnails": [
                        {"url": "https://yt3.ggpht.com/b=s16"}]}}}],
            "message": {"runs": [
                {"text": "hi "},
                {"emoji": {"emojiId": "😀"}},
                {"emoji": {"emojiId": "UC1/x", "isCustomEmoji": true,
                    "shortcuts": [":_wave:"],
                    "image": {"thumbnails": [
                        {"url": "https://yt3.ggpht.com/c=w48-h48-c-k-nd"}]}}},
                {"text": "example.com/lo...", "navigationEndpoint":
                    {"urlEndpoint": {"url":
        "https://www.youtube.com/redirect?q=https%3A%2F%2Fexample.com%2Flong"
                    }}},
                {"text": "script", "navigationEndpoint":
                    {"urlEndpoint": {"url": "javascript:alert(1)"}}}]}
        }}}})json");

    EXPECT_EQ(result.continuation, "next");
    ASSERT_EQ(result.events.size(), 1);
    EXPECT_EQ(result.events[0].kind, ChatEvent::Kind::Add);

    const auto &item = result.events[0].item;
    EXPECT_EQ(item.kind, ChatItem::Kind::Text);
    EXPECT_EQ(item.id, "id1");
    EXPECT_EQ(item.timestamp.toMSecsSinceEpoch(), 1'700'000'000'123);
    EXPECT_EQ(item.author.channelID, "UC1");
    EXPECT_EQ(item.author.login, "some.user");
    EXPECT_EQ(item.author.displayName, "some.user");
    EXPECT_EQ(item.author.avatarUrl, "https://yt4.ggpht.com/a=s64");
    EXPECT_TRUE(item.author.isModerator);
    EXPECT_FALSE(item.author.isOwner);
    EXPECT_EQ(item.author.memberBadgeTooltip, "Member (6 months)");

    const std::vector<youtube::Run> expected{
        {.text = "hi "},
        {.text = u"😀"_s},
        {.text = ":_wave:",
         .emojiUrl = "https://yt3.ggpht.com/c=w48-h48-c-k-nd"},
        {.text = "example.com/lo...", .link = "https://example.com/long"},
        {.text = "script"},
    };
    EXPECT_EQ(item.runs, expected);
}

TEST(YouTubeChatParser, OtherItems)
{
    const auto result = update(R"(
        {"addChatItemAction": {"item": {"liveChatPaidMessageRenderer": {
            "id": "paid", "authorExternalChannelId": "UC1",
            "authorName": {"simpleText": "Old Name"},
            "purchaseAmountText": {"simpleText": "$5.00"},
            "bodyBackgroundColor": 4278239141}}}},
        {"addChatItemAction": {"item": {"liveChatMembershipItemRenderer": {
            "id": "new", "authorExternalChannelId": "UC1",
            "headerSubtext": {"runs": [{"text": "Welcome to "},
                                       {"text": "Club"}]}}}}},
        {"addChatItemAction": {"item": {
            "liveChatSponsorshipsGiftPurchaseAnnouncementRenderer": {
                "id": "gift", "authorExternalChannelId": "UC2",
                "header": {"liveChatSponsorshipsHeaderRenderer": {
                    "authorName": {"simpleText": "@gifter"},
                    "primaryText": {"runs": [{"text": "Gifted 5"}]}}}}}}},
        {"addChatItemAction": {"item": {"liveChatPlaceholderItemRenderer":
            {"id": "held"}}}},
        {"addChatItemAction": {"item": {"somethingNew": {"id": "x"}}}},
        {"addBannerToLiveChatCommand": {}},
        {"replaceChatItemAction": {"targetItemId": "held", "replacementItem": {
            "liveChatTextMessageRenderer": {
                "id": "held", "authorExternalChannelId": "UC3",
                "message": {"runs": [{"text": "approved"}]}}}}},
        {"removeChatItemAction": {"targetItemId": "paid"}},
        {"removeChatItemByAuthorAction": {"externalChannelId": "UC2"}})");

    ASSERT_EQ(result.events.size(), 6);
    const auto &events = result.events;

    EXPECT_EQ(events[0].item.kind, ChatItem::Kind::Paid);
    EXPECT_EQ(events[0].item.eventText, "$5.00");
    EXPECT_EQ(events[0].item.eventColor, QColor(0, 191, 165));
    // Names can have spaces, logins can't
    EXPECT_EQ(events[0].item.author.displayName, "Old Name");
    EXPECT_EQ(events[0].item.author.login, "UC1");

    EXPECT_EQ(events[1].item.kind, ChatItem::Kind::Membership);
    EXPECT_EQ(events[1].item.eventText, "Welcome to Club");

    EXPECT_EQ(events[2].item.kind, ChatItem::Kind::Gift);
    EXPECT_EQ(events[2].item.author.login, "gifter");
    EXPECT_EQ(events[2].item.author.channelID, "UC2");

    EXPECT_EQ(events[3].kind, ChatEvent::Kind::Replace);
    EXPECT_EQ(events[3].targetID, "held");
    EXPECT_EQ(events[4].kind, ChatEvent::Kind::DeleteMessage);
    EXPECT_EQ(events[4].targetID, "paid");
    EXPECT_EQ(events[5].kind, ChatEvent::Kind::DeleteAuthor);
    EXPECT_EQ(events[5].targetID, "UC2");
}

TEST(YouTubeChatParser, UnexpectedData)
{
    // Ended streams
    EXPECT_TRUE(parseChatUpdate({}).continuation.isEmpty());
    EXPECT_TRUE(parseChatPage("").continuation.isEmpty());
    EXPECT_TRUE(
        parseChatPage("window[\"ytInitialData\"] = {").continuation.isEmpty());
    EXPECT_FALSE(parseVideoInfo({}).has_value());
    EXPECT_TRUE(parseResolvedUrl({}).videoID.isEmpty());

    const auto result = update(R"(
        5, null, [], {},
        {"addChatItemAction": null},
        {"addChatItemAction": {"item": {}}},
        {"addChatItemAction": {"item": {"liveChatTextMessageRenderer": 1}}},
        {"removeChatItemAction": {}})");
    EXPECT_TRUE(result.events.empty());
    EXPECT_EQ(result.continuation, "next");
}

TEST(YouTubeChatParser, ChatPage)
{
    const auto page = parseChatPage(R"(<script>ytcfg.set({
        "INNERTUBE_CLIENT_VERSION":"2.20261201.00.00"});</script>
        <script>window["ytInitialData"] = {"title": "a \"}\" b",
        "contents": {"liveChatRenderer": {
            "continuations": [{"timedContinuationData":
                {"continuation": "top"}}],
            "header": {"liveChatHeaderRenderer": {"viewSelector":
                {"sortFilterSubMenuRenderer": {"subMenuItems": [
                    {"title": "Top chat", "continuation":
                        {"reloadContinuationData": {"continuation": "top"}}},
                    {"title": "Live chat", "continuation":
                        {"reloadContinuationData": {"continuation": "all"}}}
                ]}}}}}}};</script>)");
    EXPECT_EQ(page.continuation, "all");
    EXPECT_EQ(page.clientVersion, "2.20261201.00.00");

    const auto disabled = parseChatPage(R"(window["ytInitialData"] =
        {"contents": {"messageRenderer": {"text":
            {"runs": [{"text": "Chat is disabled."}]}}}};)");
    EXPECT_TRUE(disabled.continuation.isEmpty());
    EXPECT_EQ(disabled.unavailableReason, "Chat is disabled.");
}

TEST(YouTubeChatParser, Video)
{
    const auto video = parseVideoInfo(json(R"({
        "videoDetails": {"videoId": "a", "title": "t", "channelId": "UC1",
                         "author": "Name", "isLive": true},
        "microformat": {"playerMicroformatRenderer": {"liveBroadcastDetails":
            {"startTimestamp": "2026-12-01T10:00:00+00:00"}}}})"));
    ASSERT_TRUE(video.has_value());
    EXPECT_TRUE(video->isLive);
    EXPECT_FALSE(video->isUpcoming);
    EXPECT_EQ(video->channelName, "Name");
    EXPECT_EQ(video->startedAt.toUTC().time(), QTime(10, 0));

    EXPECT_EQ(parseResolvedUrl(
                  json(R"({"endpoint": {"watchEndpoint": {"videoId": "a"}}})"))
                  .videoID,
              "a");
    EXPECT_EQ(
        parseResolvedUrl(
            json(R"({"endpoint": {"browseEndpoint": {"browseId": "UC1"}}})"))
            .channelID,
        "UC1");
}

TEST(YouTubeChannel, History)
{
    MockApplication app;
    auto channel = std::make_shared<YouTubeChannel>(SOURCE);
    size_t appended = 0;
    std::ignore = channel->messageAppended.connect([&](auto &&...) {
        appended++;
    });

    channel->handleEvents(
        {add("1", "a", "one"), add("2", "b", "two"),
         change(ChatEvent::Kind::Replace, "3", textItem("3", "a", "three")),
         change(ChatEvent::Kind::DeleteMessage, "1")},
        true);
    EXPECT_EQ(texts(*channel), QStringList({"one", "two", "three"}));
    EXPECT_TRUE(
        channel->findMessageByID(u"1")->flags.has(MessageFlag::Disabled));
    // No alerts for old messages
    EXPECT_EQ(appended, 0);

    // The history after a reconnect overlaps with what's there
    channel->handleEvents(
        {add("2", "b", "two"), add("3", "a", "three"), add("4", "c", "four")},
        true);
    EXPECT_EQ(texts(*channel), QStringList({"one", "two", "three", "four"}));

    channel->handleEvents({add("4", "c", "four"), add("5", "c", "five")},
                          false);
    EXPECT_EQ(texts(*channel),
              QStringList({"one", "two", "three", "four", "five"}));
    EXPECT_EQ(appended, 1);
}

TEST(YouTubeChannel, Changes)
{
    MockApplication app;
    auto channel = std::make_shared<YouTubeChannel>(SOURCE);
    channel->handleEvents(
        {add("1", "a", "one"), add("2", "b", "two"), add("3", "a", "three"),
         change(ChatEvent::Kind::Replace, "2", textItem("2", "b", "edited")),
         // Messages that were held for review were never shown
         change(ChatEvent::Kind::Replace, "9", textItem("9", "c", "held")),
         change(ChatEvent::Kind::DeleteAuthor, "UC-a"),
         change(ChatEvent::Kind::DeleteMessage, "unknown")},
        false);

    EXPECT_EQ(texts(*channel), QStringList({"one", "edited", "three", "held"}));
    const auto disabled = [&](const QString &id) {
        return channel->findMessageByID(id)->flags.has(MessageFlag::Disabled);
    };
    EXPECT_TRUE(disabled("1"));
    EXPECT_FALSE(disabled("2"));
    EXPECT_TRUE(disabled("3"));
    EXPECT_FALSE(disabled("9"));

    // What the usercard uses
    ASSERT_TRUE(channel->findAuthor("A").has_value());
    EXPECT_EQ(channel->findAuthor("A")->channelID, "UC-a");
    EXPECT_FALSE(channel->findAuthor("nobody").has_value());
    EXPECT_EQ(channel->findUserCandidates("a").size(), 2);
}

TEST(YouTubeChannel, IsNotTwitch)
{
    MockApplication app;
    auto channel = std::make_shared<YouTubeChannel>(SOURCE);
    EXPECT_FALSE(channel->isTwitchChannel());
    EXPECT_FALSE(channel->canSendMessage());
    EXPECT_FALSE(channel->isLive());

    SplitDescriptor descriptor;
    descriptor.setChannel(ChannelPtr(channel));
    const auto loaded = SplitDescriptor::loadFromJSON(descriptor.toJson());
    EXPECT_EQ(loaded.type_, "youtube");
    EXPECT_EQ(loaded.channelName_, "@streamer");
}

TEST(YouTubeMessageBuilder, Elements)
{
    MockApplication app;
    YouTubeChannel channel(SOURCE);

    auto emote = std::make_shared<Emote>(
        Emote{.name = {"catJAM"}, .images = {}, .tooltip = {}, .homePage = {}});
    EmoteMap map;
    map[EmoteName{"catJAM"}] = emote;
    const ChannelEmotes emotes{
        .seventv = std::make_shared<const EmoteMap>(std::move(map)),
    };

    auto item = textItem("1", "some.user", {});
    item.runs = {
        {.text = "hey @other.one, catJAM "},
        {.text = ":_wave:", .emojiUrl = "https://yt3.ggpht.com/c=w48-h48"},
        {.text = " example.com/lo...", .link = "https://example.com/long"},
    };
    const auto message = makeChatMessage(item, &channel, emotes).first;
    ASSERT_TRUE(message);

    EXPECT_EQ(message->messageText,
              "hey @other.one, catJAM :_wave:https://example.com/long");
    EXPECT_EQ(message->channelName, "@streamer");
    EXPECT_EQ(message->loginName, "some.user");
    EXPECT_EQ(message->userID, "UC-some.user");

    QStringList emoteNames;
    QStringList userLinks;
    QStringList mentions;
    QStringList urls;
    for (const auto &element : message->elements)
    {
        if (const auto *e = dynamic_cast<EmoteElement *>(element.get()))
        {
            emoteNames.append(e->getEmote()->name.string);
        }
        else if (const auto *mention =
                     dynamic_cast<MentionElement *>(element.get()))
        {
            mentions.append(mention->getLink().value);
        }
        else if (element->getLink().type == Link::UserInfo)
        {
            userLinks.append(element->getLink().value);
        }
        else if (element->getLink().type == Link::Url)
        {
            urls.append(element->getLink().value);
        }
    }
    EXPECT_EQ(emoteNames, QStringList({"catJAM", ":_wave:"}));
    EXPECT_EQ(userLinks, QStringList({"some.user"}));
    EXPECT_EQ(mentions, QStringList({"other.one"}));
    EXPECT_EQ(urls, QStringList({"https://example.com/long"}));
}

TEST(YouTubeMessageBuilder, Spaces)
{
    MockApplication app;
    YouTubeChannel channel(SOURCE);

    auto item = textItem("1", "a", {});
    item.runs = {
        {.text = "one two three"},
        {.text = ":_wave:", .emojiUrl = "https://yt3.ggpht.com/c=w48-h48"},
        {.text = "four "},
        {.text = "five"},
    };
    const auto message = makeChatMessage(item, &channel, {}).first;
    ASSERT_TRUE(message);

    QString shown;
    bool afterName = false;
    for (const auto &element : message->elements)
    {
        if (afterName)
        {
            // The trailing space applies to every word of an element
            const QString space = element->hasTrailingSpace() ? " " : "";
            if (const auto *text = dynamic_cast<TextElement *>(element.get()))
            {
                shown += text->words().join(space) + space;
            }
            else
            {
                shown += "(emoji)" + space;
            }
        }
        afterName |= element->getFlags().has(MessageElementFlag::Username);
    }
    EXPECT_EQ(shown, "one two three(emoji)four five ");
}

TEST(YouTubeMessageBuilder, SuperChat)
{
    MockApplication app;
    YouTubeChannel channel(SOURCE);

    auto item = textItem("1", "a", "hello");
    item.kind = ChatItem::Kind::Paid;
    item.eventText = "$5.00";
    item.eventColor = QColor(1, 2, 3);
    const auto message = makeChatMessage(item, &channel, {}).first;
    ASSERT_TRUE(message);
    EXPECT_EQ(message->messageText, "[Super Chat] $5.00 hello");
    EXPECT_TRUE(message->flags.has(MessageFlag::Highlighted));
    ASSERT_TRUE(message->highlightColor);
    EXPECT_EQ(message->highlightColor->red(), 1);
    // It's only colored, this doesn't count as a mention
    EXPECT_FALSE(message->flags.has(MessageFlag::ShowInMentions));
}

TEST(YouTubeMessageBuilder, IgnoresAndHighlights)
{
    MockApplication app;
    YouTubeChannel channel(SOURCE);

    app.settings.ignoredMessages.append(
        IgnorePhrase("spam", false, true, "", false));
    app.settings.ignoredMessages.append(
        IgnorePhrase("bad", false, false, "***", false));
    highlights::MessageHighlight highlight{u"test-streamer"};
    highlight.setPattern("streamer");
    highlight.outcome.setSound("");
    highlight.outcome.alert = false;
    app.settings.sharedHighlights.append(highlight);
    app.settings.sharedHighlights.delayedItemsChanged.invoke();

    EXPECT_FALSE(
        makeChatMessage(textItem("1", "a", "some spam"), &channel, {}).first);

    const auto replaced =
        makeChatMessage(textItem("2", "a", "a bad word"), &channel, {}).first;
    ASSERT_TRUE(replaced);
    EXPECT_EQ(replaced->messageText, "a *** word");
    EXPECT_FALSE(replaced->flags.has(MessageFlag::Highlighted));

    const auto highlighted =
        makeChatMessage(textItem("3", "a", "hi streamer"), &channel, {}).first;
    ASSERT_TRUE(highlighted);
    EXPECT_TRUE(highlighted->flags.has(MessageFlag::Highlighted));
    EXPECT_TRUE(highlighted->flags.has(MessageFlag::ShowInMentions));
}
