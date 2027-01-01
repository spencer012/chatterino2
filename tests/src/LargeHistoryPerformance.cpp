// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

// Timings for using a split with a very long history. Disabled by default, run
// them in a release build with
//   chatterino-test --gtest_also_run_disabled_tests --gtest_filter=*LargeHistoryPerformance*
//
// Every operation is timed twice: as is, and after giving up the process'
// working set. The latter is what a client that ran for days looks like, where
// Windows has taken back the memory of messages nobody looked at. Reading every
// message is much slower then.

#include "Application.hpp"
#include "common/Channel.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/emotes/EmoteController.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "messages/MessageThread.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/helper/ScrollbarHighlight.hpp"
#include "widgets/Scrollbar.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>

#include <algorithm>
#include <cstdio>
#include <functional>
#include <vector>

#ifdef Q_OS_WIN
#    include <Windows.h>
// must be included after Windows.h
#    include <Psapi.h>
#endif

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

constexpr size_t USERS = 5000;

MessagePtrMut makeMessage(size_t i)
{
    MessageBuilder builder;
    const auto user = QString("user%1").arg(i % USERS);
    builder->loginName = user;
    builder->displayName = user;
    builder->channelName = "test";
    builder->id = QString("00000000-0000-0000-0000-%1").arg(i, 12);
    builder->messageText =
        QString("message %1 with a few more words in it").arg(i);
    builder->searchText = user + ": " + builder->messageText;
    builder->timestamp = QDateTime::fromMSecsSinceEpoch(
        1'700'000'000'000 + static_cast<qint64>(i) * 50);
    builder.emplace<TimestampElement>(QTime(12, 0));
    builder.emplace<TextElement>(user + ":", MessageElementFlag::Username,
                                 MessageColor::Text, FontStyle::ChatMediumBold);
    builder.emplace<TextElement>(builder->messageText,
                                 MessageElementFlag::Text);
    if (i % 20 == 0)
    {
        builder->flags.set(MessageFlag::Highlighted);
        builder->highlightColor =
            std::make_shared<QColor>(200, static_cast<int>(i % 7), 100, 127);
    }
    return builder.release();
}

MessagePtrMut makeTimeout(size_t user, const QDateTime &time)
{
    MessageBuilder builder;
    builder->targetUser = QString("user%1").arg(user);
    builder->timestamp = time;
    builder->flags.set(MessageFlag::Timeout, MessageFlag::System,
                       MessageFlag::DoNotTriggerNotification);
    builder.emplace<TextElement>("timed out", MessageElementFlag::Text);
    return builder.release();
}

void dropWorkingSet()
{
#ifdef Q_OS_WIN
    ::K32EmptyWorkingSet(::GetCurrentProcess());
#endif
}

/// Times @a operation, including the events it queued. @a prepare isn't timed.
void measure(const char *name, const std::function<void()> &prepare,
             const std::function<void()> &operation)
{
    auto run = [&](bool trimmed, int runs) {
        std::vector<double> samples;
        for (int i = 0; i < runs; ++i)
        {
            prepare();
            QCoreApplication::processEvents();
            if (trimmed)
            {
                dropWorkingSet();
            }
            QElapsedTimer timer;
            timer.start();
            operation();
            QCoreApplication::processEvents();
            samples.push_back(static_cast<double>(timer.nsecsElapsed()) / 1e6);
        }
        std::ranges::sort(samples);
        return samples[samples.size() / 2];
    };
    const auto warm = run(false, 9);
    const auto trimmed = run(true, 3);
    std::printf("%-44s %10.3f ms %10.3f ms trimmed\n", name, warm, trimmed);
    std::fflush(stdout);
}

}  // namespace

TEST(LargeHistoryPerformance, DISABLED_Interactions)
{
    constexpr size_t COUNT = 400'000;
    MockApplication app;
    app.settings.showLastMessageIndicator = true;
    app.settings.enableSmoothScrolling = false;

    auto channel =
        std::make_shared<Channel>("test", Channel::Type::None, COUNT);
    size_t next = 0;
    auto append = [&] {
        channel->addMessage(makeMessage(next++), MessageContext::Original);
    };
    while (next < COUNT)
    {
        append();
    }

    ChannelView view(nullptr, ChannelView::Context::None, COUNT);
    view.setPausable(true);
    view.resize(400, 800);
    view.setChannel(channel);
    view.show();
    view.grab();
    view.updateLastReadMessage();
    auto *scrollbar = view.scrollbar();
    const auto nothing = [] {};

    // The first of these evicts from the full history
    measure("append a message and paint", nothing, [&] {
        append();
        view.grab();
    });
    measure("relayout (visible messages only)", nothing, [&] {
        view.queueLayout();
    });

    measure("lay out every visible message, and paint", nothing, [&] {
        app.windowManager.forceLayoutChannelViews();
        QCoreApplication::processEvents();
        view.grab();
    });
    measure("another message's image loaded, and paint", nothing, [&] {
        app.windowManager.layoutChannelViews();
        QCoreApplication::processEvents();
        view.grab();
    });

    scrollbar->setDesiredValue(scrollbar->getMinimum() + COUNT / 2);
    int step = 0;
    measure("scroll by a few messages and paint", nothing, [&] {
        scrollbar->offset(step++ % 2 == 0 ? 3 : -3);
        view.grab();
    });
    measure("append while scrolled up", nothing, append);
    measure(
        "pause (hold the pause key)",
        [&] {
            view.unpause(PauseReason::KeyboardModifier);
        },
        [&] {
            view.pause(PauseReason::KeyboardModifier);
        });
    measure(
        "unpause",
        [&] {
            view.pause(PauseReason::KeyboardModifier);
        },
        [&] {
            view.unpause(PauseReason::KeyboardModifier);
        });

    std::ignore = channel->findMessageByID(u"build the index");
    size_t user = 0;
    auto now = QDateTime::currentDateTime();
    measure("time out a user", nothing, [&] {
        now = now.addSecs(60);
        channel->addOrReplaceTimeout(makeTimeout(user++, now), now);
    });
    measure("replace a recent message", nothing, [&] {
        channel->replaceMessage(channel->getLastMessage(), makeMessage(next++));
    });
    measure(
        "find a message by ID after a replacement",
        [&] {
            channel->replaceMessage(channel->getLastMessage(),
                                    makeMessage(next++));
        },
        [&] {
            std::ignore = channel->findMessageByID(u"missing");
        });
    const auto old = channel->getMessageSnapshot()[COUNT / 4];
    measure(
        "jump to an old message",
        [&] {
            scrollbar->scrollToBottom(false);
        },
        [&] {
            view.scrollToMessage(old);
        });
    measure(
        "jump to an old message by ID",
        [&] {
            scrollbar->scrollToBottom(false);
        },
        [&] {
            view.scrollToMessageId(old->id);
        });

    // Twitch's IRC servers drop connections now and then. After reconnecting,
    // the recent history is requested and merged.
    measure("fill in 100 messages after reconnecting", nothing, [&] {
        std::vector<MessagePtr> recent;
        for (size_t i = next - 50; i < next + 50; ++i)
        {
            recent.push_back(makeMessage(i));
        }
        next += 50;
        channel->fillInMissingMessages(recent);
    });
}

TEST(LargeHistoryPerformance, DISABLED_Replies)
{
    constexpr size_t COUNT = 500'000;
    MockApplication app;
    app.settings.enableSmoothScrolling = false;

    auto channel = std::make_shared<TwitchChannel>("test");
    channel->setMessageLimit(COUNT);
    size_t next = 0;
    while (next < COUNT)
    {
        channel->addMessage(makeMessage(next++), MessageContext::Repost);
    }

    ChannelView view(nullptr, ChannelView::Context::None, COUNT);
    view.resize(400, 800);
    view.setChannel(channel);
    view.show();
    view.grab();
    // The first reply of a thread needs the index anyway
    std::ignore = channel->findMessageByID(u"build the index");
    const auto nothing = [] {};

    measure("append a message and paint", nothing, [&] {
        channel->addMessage(makeMessage(next++), MessageContext::Repost);
        view.grab();
    });

    std::shared_ptr<MessageThread> thread;
    const auto reply = [&] {
        auto msg = makeMessage(next++);
        msg->replyThread = thread;
        msg->replyParent = thread->root();
        thread->addToThread(MessagePtr(msg));
        channel->addMessage(msg, MessageContext::Repost);
        view.grab();
    };
    thread = channel->getOrCreateThread(channel->getMessageSnapshot(5)[0]);
    measure("append a reply to a visible message and paint", nothing, reply);
    thread =
        channel->getOrCreateThread(channel->getMessageSnapshot()[COUNT / 2]);
    measure("append a reply to an old message and paint", nothing, reply);
    EXPECT_GE(thread->root()->replyCount, 12);
}
