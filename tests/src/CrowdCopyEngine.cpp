// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/crowdcopy/CrowdCopyEngine.hpp"

#include "messages/Message.hpp"
#include "mocks/BaseApplication.hpp"
#include "Test.hpp"

#include <QDateTime>

#include <memory>
#include <vector>

namespace chatterino {

namespace {

MessagePtr makeMessage(const QString &user, const QString &text,
                       const QDateTime &time)
{
    auto message = std::make_shared<Message>();
    message->loginName = user;
    message->displayName = user;
    message->messageText = text;
    message->timestamp = time;
    return message;
}

void configure(mock::BaseApplication &app)
{
    app.settings.crowdCopyTimeWindowSec = 15;
    app.settings.crowdCopyDecayHalfLifeSec = 4.0F;
    app.settings.crowdCopyMinUsers = 3;
    app.settings.crowdCopyMinRatio = 0.15F;
    app.settings.crowdCopyMaxMessagesToAnalyze = 100;
}

}  // namespace

TEST(CrowdCopyEngine, IgnoresMessagesOlderThanTheWindow)
{
    mock::BaseApplication app;
    configure(app);

    // Message timestamps are local time, like the ones MessageBuilder makes.
    const auto now = QDateTime::currentDateTimeUtc();
    std::vector<MessagePtr> messages;

    // Plenty of old spam that would win if it were counted.
    for (int i = 0; i < 50; ++i)
    {
        messages.push_back(makeMessage(QString("old%1").arg(i), "old spam",
                                       now.addSecs(-120).toLocalTime()));
    }
    for (int i = 0; i < 3; ++i)
    {
        messages.push_back(makeMessage(QString("new%1").arg(i), "fresh",
                                       now.addSecs(-2).toLocalTime()));
    }

    const auto result = CrowdCopyEngine::evaluate(messages, now);
    EXPECT_EQ(result.text, "fresh");
    EXPECT_EQ(result.userCount, 3);
}

TEST(CrowdCopyEngine, ToleratesSlightlyOutOfOrderTimestamps)
{
    mock::BaseApplication app;
    configure(app);

    const auto now = QDateTime::currentDateTimeUtc();
    std::vector<MessagePtr> messages{
        makeMessage("a", "pog", now.addSecs(-5).toLocalTime()),
        makeMessage("b", "pog", now.addSecs(-4).toLocalTime()),
        // Just outside the window but within the slack: skipped, but the
        // scan must keep going past it.
        makeMessage("late", "other",
                    now.addSecs(-static_cast<qint64>(
                                    15 + CrowdCopyEngine::ORDER_SLACK_SECONDS -
                                    1))
                        .toLocalTime()),
        makeMessage("c", "pog", now.addSecs(-1).toLocalTime()),
    };

    const auto result = CrowdCopyEngine::evaluate(messages, now);
    EXPECT_EQ(result.text, "pog");
    EXPECT_EQ(result.userCount, 3);
}

}  // namespace chatterino
