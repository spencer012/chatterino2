// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

// Long histories use indices and only update what changed. These tests make
// random changes and compare the results with the obvious (slow) way.

#include "Application.hpp"
#include "common/Channel.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/emotes/EmoteController.hpp"
#include "messages/layouts/MessageLayout.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "messages/MessageViewQueue.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/helper/ScrollbarHighlight.hpp"
#include "widgets/Scrollbar.hpp"

#include <algorithm>
#include <deque>
#include <memory>
#include <random>
#include <unordered_set>
#include <vector>

using namespace chatterino;

namespace {

class MockApplication : public mock::BaseApplication
{
public:
    MockApplication()
        : windowManager(this->args_, this->paths_, this->settings, this->theme,
                        this->fonts)
    {
    }

    WindowManager *getWindows() override
    {
        return &this->windowManager;
    }

    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    EmoteController *getEmotes() override
    {
        return &this->emotes;
    }

    AccountController accounts;
    WindowManager windowManager;
    mock::MockTwitchIrcServer twitch;
    EmoteController emotes;
};

constexpr qint64 START_MS = 1'700'000'000'000;

MessagePtrMut makeMessage(int id, qint64 timeMs, int user)
{
    MessageBuilder builder;
    builder->id = QString::number(id);
    builder->loginName = QString("User%1").arg(user);
    builder->timestamp = QDateTime::fromMSecsSinceEpoch(START_MS + timeMs);
    if (id % 11 == 0)
    {
        builder->flags.set(MessageFlag::Highlighted);
        builder->highlightColor =
            std::make_shared<QColor>(id % 256, (id / 256) % 256, 1);
    }
    builder.emplace<TextElement>(QString::number(id), MessageElementFlag::Text);
    return builder.release();
}

MessagePtrMut makeSystem(int id)
{
    MessageBuilder builder;
    builder->flags.set(MessageFlag::System);
    builder->timestamp = QDateTime::currentDateTime();
    if (id % 2 == 0)
    {
        builder->timeoutUser = QString("user%1").arg(id % 40);
    }
    builder.emplace<TextElement>("system", MessageElementFlag::Text);
    return builder.release();
}

/// What fillInMissingMessages did when it went through the whole history
std::vector<MessagePtr> fillInNaively(const std::vector<MessagePtr> &snapshot,
                                      const std::vector<MessagePtr> &messages,
                                      size_t limit)
{
    std::unordered_set<QString> ids;
    for (const auto &msg : snapshot)
    {
        if (!msg->flags.has(MessageFlag::System) && !msg->id.isEmpty())
        {
            ids.insert(msg->id);
        }
    }
    std::vector<MessagePtr> incoming;
    for (const auto &msg : messages)
    {
        if (msg->id.isEmpty() || ids.insert(msg->id).second)
        {
            incoming.push_back(msg);
        }
    }
    std::ranges::stable_sort(incoming, [](const auto &a, const auto &b) {
        return a->timestamp < b->timestamp;
    });
    std::vector<MessagePtr> merged;
    size_t next = 0;
    for (const auto &msg : incoming)
    {
        while (next < snapshot.size() &&
               (snapshot[next]->flags.has(MessageFlag::System) ||
                snapshot[next]->timestamp <= msg->timestamp))
        {
            merged.push_back(snapshot[next++]);
        }
        merged.push_back(msg);
    }
    merged.insert(merged.end(),
                  snapshot.begin() + static_cast<std::ptrdiff_t>(next),
                  snapshot.end());
    if (merged.size() > limit)
    {
        merged.erase(merged.begin(),
                     merged.end() - static_cast<std::ptrdiff_t>(limit));
    }
    return merged;
}

void expectConsistent(Channel &channel, ChannelView &view)
{
    const auto messages = channel.getMessageSnapshot();
    const auto &layouts = view.getMessagesSnapshot();
    ASSERT_EQ(layouts.size(), messages.size());
    const auto highlights = view.scrollbar()->getHighlights();
    ASSERT_EQ(highlights.size(), messages.size());
    for (size_t i = 0; i < messages.size(); ++i)
    {
        ASSERT_EQ(layouts[i]->getMessagePtr(), messages[i]) << i;
        const auto expected = messages[i]->getScrollBarHighlight();
        ASSERT_EQ(highlights[i].isNull(), expected.isNull()) << i;
        if (!expected.isNull())
        {
            ASSERT_EQ(highlights[i].getColor(), expected.getColor()) << i;
        }
        if (i > 0)
        {
            ASSERT_NE(
                layouts[i]->flags.has(MessageLayoutFlag::AlternateBackground),
                layouts[i - 1]->flags.has(
                    MessageLayoutFlag::AlternateBackground))
                << i;
        }
    }
    ASSERT_EQ(view.scrollbar()->getMaximum() - view.scrollbar()->getMinimum(),
              static_cast<qreal>(messages.size()));

    for (int user = 0; user < 40; user += 13)
    {
        // Names are compared case insensitively
        const auto login = QString("useR%1").arg(user);
        const auto isAbout = [&](const MessagePtr &msg) {
            return msg->loginName.compare(login, Qt::CaseInsensitive) == 0 ||
                   msg->timeoutUser.compare(login, Qt::CaseInsensitive) == 0;
        };
        std::vector<MessagePtr> expected;
        std::ranges::copy_if(messages, std::back_inserter(expected), isAbout);
        auto actual = channel.findUserCandidates(login);
        std::erase_if(actual, [&](const auto &msg) {
            return !isAbout(msg);
        });
        ASSERT_EQ(actual, expected);
    }

    std::unordered_set<QString> seen;
    for (size_t i = messages.size(); i-- > 0;)
    {
        const auto &id = messages[i]->id;
        if (!id.isEmpty() && seen.insert(id).second && i % 7 == 0)
        {
            ASSERT_EQ(channel.findMessageByID(id), messages[i]) << i;
        }
    }
    ASSERT_EQ(channel.findMessageByID(u"missing"), nullptr);
}

}  // namespace

TEST(LargeHistory, RandomChangesMatchFullRebuild)
{
    MockApplication app;
    // Long enough to use the indices
    constexpr size_t LIMIT = 10'500;
    std::mt19937 rng(1234);  // NOLINT(cert-msc51-cpp)
    auto random = [&](int max) {
        return std::uniform_int_distribution<int>(0, max - 1)(rng);
    };

    auto channel =
        std::make_shared<Channel>("test", Channel::Type::None, LIMIT);
    ChannelView view(nullptr, ChannelView::Context::None, LIMIT);
    view.resize(300, 200);
    view.setChannel(channel);

    int nextID = 0;
    qint64 now = 0;
    auto next = [&] {
        now += 20 + random(100);
        // Not strictly sorted by time
        return makeMessage(nextID++, now - random(300), random(40));
    };
    for (size_t i = 0; i < LIMIT - 200; ++i)
    {
        channel->addMessage(next(), MessageContext::Original);
    }
    ASSERT_NO_FATAL_FAILURE(expectConsistent(*channel, view));

    for (int round = 0; round < 60; ++round)
    {
        SCOPED_TRACE(round);
        for (int i = random(60); i > 0; --i)
        {
            channel->addMessage(random(10) == 0 ? makeSystem(nextID++) : next(),
                                MessageContext::Original);
        }

        const auto before = channel->getMessageSnapshot();
        switch (round % 4)
        {
            case 0: {
                // Reconnecting: some messages are known, some are new
                std::vector<MessagePtr> recent;
                const auto from = now - 20'000;
                for (int i = 0; i < 100; ++i)
                {
                    recent.push_back(makeMessage(1'000'000 + round * 1000 + i,
                                                 from + i * 220 + random(200),
                                                 random(40)));
                }
                for (size_t i = before.size() - 150; i < before.size(); ++i)
                {
                    if (!before[i]->flags.has(MessageFlag::System))
                    {
                        recent.push_back(before[i]->clone());
                    }
                }
                channel->fillInMissingMessages(recent);
                ASSERT_EQ(channel->getMessageSnapshot(),
                          fillInNaively(before, recent, LIMIT));
            }
            break;
            case 1: {
                const auto index = static_cast<size_t>(
                    random(static_cast<int>(before.size())));
                auto replacement = next();
                replacement->timestamp = before[index]->timestamp;
                channel->replaceMessage(before[index], replacement);
            }
            break;
            case 2: {
                // Older messages, all over the place
                std::vector<MessagePtr> old;
                for (int i = 0; i < 20; ++i)
                {
                    old.push_back(makeMessage(2'000'000 + round * 1000 + i,
                                              random(static_cast<int>(now)),
                                              random(40)));
                }
                channel->fillInMissingMessages(old);
                ASSERT_EQ(channel->getMessageSnapshot(),
                          fillInNaively(before, old, LIMIT));
            }
            break;
            default: {
                channel->setMessageLimit(LIMIT - 100);
                channel->setMessageLimit(LIMIT);
                std::vector<MessagePtr> start;
                for (int i = 0; i < 50; ++i)
                {
                    start.push_back(makeMessage(3'000'000 + round * 1000 + i,
                                                i - 1000, random(40)));
                }
                channel->addMessagesAtStart(start);
            }
            break;
        }
        ASSERT_NO_FATAL_FAILURE(expectConsistent(*channel, view));
    }
}

TEST(LargeHistory, TimeoutDisablesEveryMessageOfTheUser)
{
    MockApplication app;
    Channel channel("test", Channel::Type::None, 1000);
    for (int i = 0; i < 1500; ++i)
    {
        channel.addMessage(makeMessage(i, i, i % 7), MessageContext::Original);
        if (i == 1200)
        {
            const auto now = QDateTime::currentDateTime();
            auto timeout = std::make_shared<Message>();
            timeout->timeoutUser = "User3";
            timeout->flags.set(MessageFlag::Timeout);
            timeout->timestamp = now;
            channel.addOrReplaceTimeout(timeout, now);
        }
    }
    size_t disabled = 0;
    for (const auto &message : channel.getMessageSnapshot())
    {
        const auto id = message->id.toInt();
        const bool expected = message->loginName == "User3" && id <= 1200;
        EXPECT_EQ(message->flags.has(MessageFlag::Disabled), expected) << id;
        disabled += expected ? 1 : 0;
    }
    EXPECT_GT(disabled, 0);
}

TEST(LargeHistory, FillingInKeepsScrollPositionSelectionAndLastRead)
{
    MockApplication app;
    app.settings.showLastMessageIndicator = true;
    app.settings.enableSmoothScrolling = false;
    constexpr size_t LIMIT = 400;
    auto channel =
        std::make_shared<Channel>("test", Channel::Type::None, LIMIT);
    ChannelView view(nullptr, ChannelView::Context::None, LIMIT);
    view.resize(300, 200);
    view.setChannel(channel);
    for (int i = 0; i < 400; ++i)
    {
        channel->addMessage(makeMessage(i, i * 1000, 1),
                            MessageContext::Original);
    }
    view.show();
    view.grab();
    view.updateLastReadMessage();
    auto *scrollbar = view.scrollbar();
    scrollbar->setDesiredValue(scrollbar->getMinimum() + 200);
    const auto top = [&] {
        return view.getMessagesSnapshot()[static_cast<size_t>(
            scrollbar->getRelativeCurrentValue())];
    };
    const auto before = top();
    const auto newest = view.getMessagesSnapshot().back();

    std::vector<MessagePtr> missing;
    for (int i = 0; i < 30; ++i)
    {
        missing.push_back(makeMessage(1000 + i, 390'500, 1));
    }
    channel->fillInMissingMessages(missing);
    view.grab();
    ASSERT_NO_FATAL_FAILURE(expectConsistent(*channel, view));
    EXPECT_EQ(top(), before);
    // Known messages keep their layout
    EXPECT_EQ(view.getMessagesSnapshot().back(), newest);
}

TEST(MessageViewQueue, FrozenItemsMatchCopyUnderRandomChanges)
{
    std::mt19937 rng(99);  // NOLINT(cert-msc51-cpp)
    auto random = [&](size_t max) {
        return std::uniform_int_distribution<size_t>(0, max - 1)(rng);
    };
    for (int round = 0; round < 200; ++round)
    {
        SCOPED_TRACE(round);
        MessageViewQueue<int> queue(20);
        std::deque<int> live;
        std::vector<int> frozen;
        bool isFrozen = false;
        int64_t frozenFirst = 0;
        int next = 0;
        size_t limit = 20;
        for (int step = 0; step < 150; ++step)
        {
            const auto action = random(24);
            if (action < 16)
            {
                queue.pushBack(next);
                live.push_back(next++);
                if (live.size() > limit)
                {
                    live.pop_front();
                }
            }
            else if (action == 16)
            {
                queue.freeze();
                frozen.assign(live.begin(), live.end());
                frozenFirst = queue.firstSequence();
                isFrozen = true;
            }
            else if (action == 17)
            {
                queue.thaw();
                isFrozen = false;
            }
            else if (action == 18 && !live.empty())
            {
                const auto index = random(live.size());
                queue.replaceItem(index, next);
                live[index] = next++;
            }
            else if (action == 19)
            {
                queue.pushFront({next, next + 1, next + 2});
                for (int i = 2; i >= 0 && live.size() < limit; --i)
                {
                    live.push_front(next + i);
                }
                next += 3;
            }
            else if (action == 20)
            {
                limit = 10 + random(15);
                queue.setLimit(limit);
                while (live.size() > limit)
                {
                    live.pop_front();
                }
            }
            else if (action == 21 && !live.empty())
            {
                const auto removed = random(live.size());
                const auto keep = random(live.size() - removed);
                queue.replaceTail(removed, keep, {next});
                live.erase(live.begin(),
                           live.begin() + static_cast<std::ptrdiff_t>(removed));
                live.resize(keep);
                live.push_back(next++);
            }
            else if (action == 22 && random(4) == 0)
            {
                queue.takeAll();
                live.clear();
            }

            ASSERT_EQ(
                std::vector<int>(queue.live().begin(), queue.live().end()),
                std::vector<int>(live.begin(), live.end()));
            const auto &visible = queue.visible();
            const auto expected =
                isFrozen ? frozen : std::vector<int>(live.begin(), live.end());
            ASSERT_EQ(std::vector<int>(visible.begin(), visible.end()),
                      expected);
            ASSERT_EQ(std::vector<int>(visible.rbegin(), visible.rend()),
                      std::vector<int>(expected.rbegin(), expected.rend()));
            if (isFrozen)
            {
                ASSERT_EQ(queue.firstVisibleSequence(), frozenFirst);
            }
        }
    }
}
