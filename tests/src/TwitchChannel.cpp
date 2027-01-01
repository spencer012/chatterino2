// SPDX-FileCopyrightText: 2025 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/TwitchChannel.hpp"

#include "controllers/accounts/AccountController.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageThread.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/Logging.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "Test.hpp"

#include <QDateTime>
#include <QString>

#include <memory>
#include <tuple>
#include <vector>

namespace chatterino {

namespace {

class LiveUpdateApplication : public mock::BaseApplication
{
public:
    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    ILogging *getChatLogger() override
    {
        return &this->logging;
    }

    AccountController accounts;
    mock::MockTwitchIrcServer twitch;
    mock::EmptyLogging logging;
};

class MockApplication : public mock::BaseApplication
{
public:
    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    ILogging *getChatLogger() override
    {
        return &this->logging;
    }

    AccountController accounts;
    mock::MockTwitchIrcServer twitch;
    mock::EmptyLogging logging;
};

}  // namespace

TEST(TwitchChannel, LiveUpdateGrouping)
{
    LiveUpdateApplication app;
    auto channel = std::make_shared<TwitchChannel>("testchannel");
    const auto addEmote = [&](const QString &name, const QDateTime &time) {
        channel->addOrReplaceLiveUpdatesAddRemove(true, "BTTV", {}, name, time);
    };
    const auto time =
        QDateTime::fromString("1984-04-20T21:37:00Z", Qt::ISODate);

    addEmote("FirstEmote", time);
    ASSERT_EQ(channel->countMessages(), 1);
    auto first = channel->getLastMessage();
    EXPECT_EQ(first->timestamp, time);

    // Grouping considers the date, not only the time.
    const auto nextDay = time.addDays(1);
    addEmote("SecondEmote", nextDay);
    ASSERT_EQ(channel->countMessages(), 2);
    EXPECT_EQ(channel->getMessageSnapshot().at(0), first);
    EXPECT_FALSE(first->messageText.contains("SecondEmote"));

    // An update less than 5 seconds later joins the group.
    addEmote("ThirdEmote", nextDay.addSecs(4));
    ASSERT_EQ(channel->countMessages(), 2);
    auto grouped = channel->getLastMessage();
    EXPECT_TRUE(grouped->messageText.contains("SecondEmote"));
    EXPECT_TRUE(grouped->messageText.contains("ThirdEmote"));
    EXPECT_EQ(grouped->timestamp, nextDay.addSecs(4));

    // Updates more than five seconds apart start a new group.
    addEmote("FourthEmote", nextDay.addSecs(10));
    EXPECT_EQ(channel->countMessages(), 3);
}

namespace {

MessagePtrMut makeChatMessage(const QString &id, int second)
{
    MessageBuilder builder;
    builder->id = id;
    builder->timestamp = QDateTime::fromSecsSinceEpoch(1'700'000'000 + second);
    return builder.release();
}

/// A reply, built like IrcMessageHandler and MessageBuilder do it
MessagePtrMut makeReply(const QString &id, int second,
                        const std::shared_ptr<MessageThread> &thread,
                        const MessagePtr &parent)
{
    auto msg = makeChatMessage(id, second);
    msg->replyThread = thread;
    msg->replyParent = parent;
    thread->addToThread(MessagePtr(msg));
    return msg;
}

}  // namespace

TEST(TwitchChannel, ReplyCountsOfLiveMessages)
{
    MockApplication app;
    auto channel = std::make_shared<TwitchChannel>("testchannel");
    int signals = 0;
    std::ignore = channel->replyCountsChanged.connect([&] {
        ++signals;
    });

    auto root = makeChatMessage("root", 0);
    channel->addMessage(root, MessageContext::Original);
    channel->addMessage(makeChatMessage("other", 1), MessageContext::Original);
    EXPECT_EQ(root->replyCount, 0);
    EXPECT_EQ(signals, 0);

    auto thread = channel->getOrCreateThread(root);
    EXPECT_EQ(root->replyCount, 0);

    auto first = makeReply("first", 2, thread, root);
    channel->addMessage(first, MessageContext::Original);
    EXPECT_EQ(root->replyCount, 1);
    EXPECT_EQ(first->replyCount, 0);
    EXPECT_EQ(signals, 1);

    // A reply to a reply counts for both
    channel->addMessage(makeReply("second", 3, thread, first),
                        MessageContext::Original);
    EXPECT_EQ(root->replyCount, 2);
    EXPECT_EQ(first->replyCount, 1);
    EXPECT_EQ(channel->findMessageByID(u"other")->replyCount, 0);

    // The reply thread popup adds the same messages to its own channel
    auto popupChannel = std::make_shared<TwitchChannel>("testchannel");
    for (const auto &msg : channel->getMessageSnapshot())
    {
        popupChannel->addMessage(msg, MessageContext::Repost);
    }
    EXPECT_EQ(root->replyCount, 2);
    EXPECT_EQ(first->replyCount, 1);

    // Messages keep their count when they're replaced, and the replacement is
    // updated from then on
    auto replacement = makeChatMessage("root", 0);
    channel->replaceMessage(root, replacement);
    EXPECT_EQ(replacement->replyCount, 2);
    channel->addMessage(makeReply("third", 4, thread, root),
                        MessageContext::Original);
    EXPECT_EQ(replacement->replyCount, 3);
}

TEST(TwitchChannel, ReplyCountsOfLoadedHistory)
{
    MockApplication app;
    auto channel = std::make_shared<TwitchChannel>("testchannel");

    auto root = makeChatMessage("root", 0);
    auto thread = channel->getOrCreateThread(root);
    channel->addMessagesAtStart({
        root,
        makeChatMessage("other", 1),
        makeReply("first", 2, thread, root),
        makeReply("second", 3, thread, root),
    });
    EXPECT_EQ(root->replyCount, 2);

    // After a reconnect, the history also has messages that are loaded already
    channel->fillInMissingMessages({
        makeChatMessage("root", 0),
        makeReply("first", 2, thread, root),
        makeReply("second", 3, thread, root),
        makeReply("third", 4, thread, root),
    });
    EXPECT_EQ(channel->countMessages(), 5);
    EXPECT_EQ(root->replyCount, 3);

    // The start of the thread isn't loaded
    auto gone = makeChatMessage("gone", 0);
    auto goneThread = channel->getOrCreateThread(gone);
    channel->addMessage(makeReply("fourth", 5, goneThread, gone),
                        MessageContext::Original);
    EXPECT_EQ(gone->replyCount, 0);
    EXPECT_EQ(root->replyCount, 3);
}

TEST(TwitchChannel, NameOptions)
{
    MockApplication app;
    auto channel = std::make_shared<TwitchChannel>("testchannel");
    ASSERT_EQ(channel->getName(), "testchannel");
    ASSERT_EQ(channel->getDisplayName(), "testchannel");
    ASSERT_EQ(channel->getLocalizedName(), "testchannel");
}

}  // namespace chatterino

namespace chatterino::detail {

TEST(TwitchChannelDetail_isUnknownCommand, good)
{
    // clang-format off
    std::vector<QString> cases{
        "/me hello",
        ".me hello",
        "/ hello",
        ". hello",
        "/ /hello",
        ". .hello",
        "/ .hello",
        ". /hello",
        ".", // this results in an empty message but not in an error (twitchdev/issues#1019)
        "/me",
        ".me",
        "..",
        "...",
        "....",
        "",
        "foo",
        "a",
        "!",
        ". .",
        ". ..",
        ".. ..",
        ".. .",
        "/ /",
        "/ .",
        ". /",
        ". ./",
        ".. /",
        ".. me",
        ". me",
    };
    // clang-format on

    for (const auto &input : cases)
    {
        ASSERT_FALSE(isUnknownCommand(input))
            << input << " should not be considered an unknown command";
    }
}

TEST(TwitchChannelDetail_isUnknownCommand, bad)
{
    // clang-format off
    std::vector<QString> cases{
        "/badcommand",
        ".badcommand",
        "/badcommand hello",
        ".badcommand hello",
        "/@badcommand hello",
        ".@badcommand hello",
        "/bann username ban reason",
        "/bann username",
        "//",
        "./",
        "./me",
        "./w",
        "/.",
        "/.me",
        "/.w",
        "/,me",
    };
    // clang-format on

    for (const auto &input : cases)
    {
        ASSERT_TRUE(isUnknownCommand(input))
            << input << " should be considered an unknown command";
    }
}

}  // namespace chatterino::detail
