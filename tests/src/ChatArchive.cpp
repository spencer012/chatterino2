// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/chatarchive/ChatArchiveImpl.hpp"
#include "Test.hpp"

#include <QJsonDocument>

using namespace chatterino;
using namespace chatterino::chatarchive;
using namespace chatterino::chatarchive::detail;

namespace {

QJsonObject json(const char *text)
{
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(text, &error);
    EXPECT_EQ(error.error, QJsonParseError::NoError) << error.errorString();
    return document.object();
}

const QString BASE = "https://archive.example.net/api/v1";

}  // namespace

TEST(ChatArchive, NormalizeBaseUrl)
{
    EXPECT_EQ(normalizeBaseUrl("https://archive.example.net"), BASE);
    EXPECT_EQ(normalizeBaseUrl("  https://archive.example.net/  "), BASE);
    EXPECT_EQ(normalizeBaseUrl("https://archive.example.net/api/v1"), BASE);
    EXPECT_EQ(normalizeBaseUrl("https://archive.example.net/api/v1//"), BASE);
    EXPECT_EQ(normalizeBaseUrl("http://127.0.0.1:48132"),
              "http://127.0.0.1:48132/api/v1");
    EXPECT_EQ(normalizeBaseUrl("https://example.net/logger"),
              "https://example.net/logger/api/v1");

    EXPECT_EQ(normalizeBaseUrl(""), "");
    EXPECT_EQ(normalizeBaseUrl("   "), "");
    EXPECT_EQ(normalizeBaseUrl("archive.example.net"), "");
    EXPECT_EQ(normalizeBaseUrl("ftp://archive.example.net"), "");
    EXPECT_EQ(normalizeBaseUrl("https://"), "");
}

TEST(ChatArchive, IrcUrl)
{
    EXPECT_EQ(ircUrl(BASE, "forsen", {}).toString(QUrl::FullyEncoded),
              BASE + "/channels/forsen/irc?limit=800");

    IrcQuery window;
    window.limit = 5000;
    window.beforeMs = 1700000900001;
    window.afterMs = 1700000000000;
    EXPECT_EQ(ircUrl(BASE, "forsen", window).toString(QUrl::FullyEncoded),
              BASE + "/channels/forsen/irc?limit=5000&before=1700000900001"
                     "&after=1700000000000");

    // A cursor continues an earlier query, so it replaces "before"
    IrcQuery next = window;
    next.cursor = "1700000100000:ab+c/d=";
    EXPECT_EQ(ircUrl(BASE, "forsen", next).toString(QUrl::FullyEncoded),
              BASE + "/channels/forsen/irc?limit=5000"
                     "&cursor=1700000100000%3Aab%2Bc%2Fd%3D"
                     "&after=1700000000000");

    IrcQuery user;
    user.limit = 200;
    user.userID = "12345";
    user.userLogin = "SomeUser";
    EXPECT_EQ(ircUrl(BASE, "forsen", user).toString(QUrl::FullyEncoded),
              BASE + "/channels/forsen/irc?limit=200&user_id=12345"
                     "&user_login=someuser");
}

TEST(ChatArchive, OtherUrls)
{
    EXPECT_EQ(channelsUrl(BASE).toString(), BASE + "/channels");

    EXPECT_EQ(userStatsUrl(BASE, "forsen", "12345", "SomeUser")
                  .toString(QUrl::FullyEncoded),
              BASE + "/channels/forsen/users/12345?login=someuser");
    EXPECT_EQ(
        userStatsUrl(BASE, "forsen", "12345", "").toString(QUrl::FullyEncoded),
        BASE + "/channels/forsen/users/12345");
    // The id is unknown until Twitch answered, and never for deleted accounts
    EXPECT_EQ(userStatsUrl(BASE, "forsen", "", "SomeUser")
                  .toString(QUrl::FullyEncoded),
              BASE + "/channels/forsen/users/login%3Asomeuser");
}

TEST(ChatArchive, LineTime)
{
    EXPECT_EQ(lineTimeMs(u"@badges=;rm-received-ts=1700000000123;"
                         u"tmi-sent-ts=1700000000001 :a!a@a PRIVMSG #b :hi"),
              1700000000123);
    EXPECT_EQ(
        lineTimeMs(u"@tmi-sent-ts=1700000000001;id=abc :a!a@a PRIVMSG #b :hi"),
        1700000000001);
    // Tags only count before the first space
    EXPECT_EQ(lineTimeMs(u"@id=abc :a!a@a PRIVMSG #b :tmi-sent-ts=5;x"), 0);
    EXPECT_EQ(lineTimeMs(u":a!a@a PRIVMSG #b :hi"), 0);
    EXPECT_EQ(lineTimeMs(u""), 0);
}

TEST(ChatArchive, ParseIrcPage)
{
    const auto page = parseIrcPage(json(R"({
        "channel_login": "forsen",
        "room_id": "22484632",
        "messages": [
            "@rm-received-ts=1700000000100;historical=1 :a!a@a PRIVMSG #forsen :one",
            "",
            "@rm-received-ts=1700000000200;historical=1 :b!b@b PRIVMSG #forsen :two"
        ],
        "count": 2,
        "oldest_ts": 1700000000100,
        "newest_ts": 1700000000200,
        "has_more": true,
        "prev_cursor": "abc",
        "error": null,
        "error_code": null
    })"));

    ASSERT_EQ(page.lines.size(), 2);
    EXPECT_TRUE(page.lines[0].endsWith(":one"));
    EXPECT_TRUE(page.lines[1].endsWith(":two"));
    EXPECT_EQ(page.oldestMs, 1700000000100);
    EXPECT_EQ(page.newestMs, 1700000000200);
    EXPECT_TRUE(page.hasMore);
    EXPECT_EQ(page.prevCursor, "abc");
}

TEST(ChatArchive, ParseIrcPageWithoutBounds)
{
    // Times come from the lines when the answer leaves them out, and a page
    // without a cursor is the last one that can be asked for
    const auto page = parseIrcPage(json(R"({
        "messages": [
            "@tmi-sent-ts=1700000000100 :a!a@a PRIVMSG #forsen :one",
            "@tmi-sent-ts=1700000000300 :b!b@b PRIVMSG #forsen :two"
        ],
        "has_more": true
    })"));

    EXPECT_EQ(page.oldestMs, 1700000000100);
    EXPECT_EQ(page.newestMs, 1700000000300);
    EXPECT_FALSE(page.hasMore);

    const auto empty = parseIrcPage(json(R"({"messages": []})"));
    EXPECT_TRUE(empty.lines.isEmpty());
    EXPECT_EQ(empty.oldestMs, 0);
    EXPECT_FALSE(empty.hasMore);
}

TEST(ChatArchive, ParseError)
{
    const QByteArray busy =
        R"({"error":{"code":"busy","message":"Too many queries"}})";

    auto error = parseError(std::nullopt, {}, "Connection refused");
    EXPECT_EQ(error.kind, ErrorKind::Unreachable);
    EXPECT_EQ(error.message, "Connection refused");
    EXPECT_EQ(parseError(std::nullopt, {}, {}).message, "No response");

    error = parseError(
        404, R"({"error":{"code":"not_found","message":"Unknown channel"}})",
        {});
    EXPECT_EQ(error.kind, ErrorKind::NotFound);
    EXPECT_EQ(error.message, "Unknown channel");

    EXPECT_EQ(parseError(401, {}, {}).kind, ErrorKind::Unauthorized);
    EXPECT_EQ(parseError(401, {}, {}).message, "HTTP 401");
    EXPECT_EQ(parseError(403, {}, {}).kind, ErrorKind::Unauthorized);

    EXPECT_EQ(parseError(429, busy, {}).kind, ErrorKind::Busy);
    EXPECT_EQ(parseError(503, busy, {}).kind, ErrorKind::Busy);
    EXPECT_EQ(parseError(429, busy, {}).message, "Too many queries");

    // The proxy answered for an archive that is down
    EXPECT_EQ(parseError(502, "<html>Bad Gateway</html>", {}).kind,
              ErrorKind::Unreachable);
    EXPECT_EQ(parseError(504, {}, {}).kind, ErrorKind::Unreachable);

    EXPECT_EQ(parseError(500, {}, {}).kind, ErrorKind::Other);
    EXPECT_EQ(parseError(400, "not json", {}).message, "HTTP 400");
}

TEST(ChatArchive, ParseChannels)
{
    const auto channels = parseChannels(json(R"({
        "generated_at": "2026-12-15T06:00:00Z",
        "count": 4,
        "channels": [
            {"channel_login": "NewName", "room_id": "111", "display_name": null,
             "aliases": ["OldName", "newname", ""], "status": "configured",
             "join_state": "joined", "collected": true,
             "first_message_at": "2023-01-06T19:02:11Z",
             "last_message_at": "2026-12-15T05:59:58.123Z",
             "messages_estimate": 31250000},
            {"channel_login": "imported", "room_id": "222", "aliases": [],
             "status": "import_only", "join_state": null, "collected": false,
             "first_message_at": "2020-05-01T00:00:00Z",
             "last_message_at": "2021-05-01T00:00:00Z",
             "messages_estimate": null},
            {"channel_login": "room:333", "room_id": "333", "aliases": [],
             "status": "discovered_shared_only", "collected": false,
             "first_message_at": null, "last_message_at": null},
            {"room_id": "444"}
        ]
    })"));

    ASSERT_EQ(channels.size(), 3);

    EXPECT_EQ(channels[0].login, "newname");
    EXPECT_EQ(channels[0].roomID, "111");
    EXPECT_EQ(channels[0].aliases, QStringList{"oldname"});
    EXPECT_EQ(channels[0].status, "configured");
    EXPECT_TRUE(channels[0].collecting);
    EXPECT_EQ(channels[0].firstMessageAt.toMSecsSinceEpoch(), 1673031731000);
    EXPECT_EQ(channels[0].lastMessageAt.toMSecsSinceEpoch(), 1797314398123);

    EXPECT_EQ(channels[1].login, "imported");
    EXPECT_EQ(channels[1].status, "import_only");
    EXPECT_FALSE(channels[1].collecting);
    EXPECT_TRUE(channels[1].lastMessageAt.isValid());

    EXPECT_EQ(channels[2].login, "room:333");
    EXPECT_FALSE(channels[2].collecting);
    EXPECT_FALSE(channels[2].firstMessageAt.isValid());
    EXPECT_FALSE(channels[2].lastMessageAt.isValid());
}

TEST(ChatArchive, ParseUserStats)
{
    const auto stats = parseUserStats(json(R"({
        "channel_login": "somechannel", "room_id": "111",
        "user_id": "123456", "login": "newname", "display_name": "NewName",
        "logins": ["newname", "oldname"],
        "names": [
            {"login": "oldname", "display_name": "OldName",
             "first_seen_at": "2022-01-01T00:00:00Z",
             "last_seen_at": "2023-01-01T00:00:00Z"},
            {"login": "newname", "display_name": "NewName",
             "first_seen_at": "2023-01-01T00:00:01Z",
             "last_seen_at": "2026-12-01T00:00:00Z"}
        ],
        "messages": {"total": 4123, "live": 4000, "imported": 123,
                     "first_message_at": "2022-01-01T10:00:00Z",
                     "last_message_at": "2026-12-01T10:00:00.500Z",
                     "last_24h": 12, "last_7d": 80, "last_30d": 310,
                     "active_days": 211,
                     "active_days_timezone": "America/Chicago"},
        "moderation": {"timeouts": 3, "timeout_seconds_total": 1260,
                       "last_timeout": {"at": "2026-11-01T00:00:00Z",
                                        "duration_s": 600},
                       "bans": 0, "last_ban_at": null,
                       "messages_deleted": 2,
                       "last_message_deleted_at": "2026-10-01T00:00:00Z"},
        "subscription": {"notices": 14,
                         "first_notice_at": "2025-01-01T00:00:00Z",
                         "last_notice_at": "2026-11-20T00:00:00Z",
                         "last_notice": {"at": "2026-11-20T00:00:00Z",
                                         "kind": "resub", "notice": "resub",
                                         "months": 14, "tier": "Tier 1",
                                         "source": "live"},
                         "badge_months": 15, "badge_tier": 1,
                         "gifts_given": 25, "gifts_received": 1},
        "bits": {"total": 5200, "cheers": 7},
        "latest": null,
        "archive": {"first_seen_at": "2022-01-01T00:00:00Z",
                    "last_seen_at": "2026-12-01T00:00:00Z",
                    "channels": 4, "other_channels": 3,
                    "top_other_channels": [
                        {"channel_login": "otherchannel", "messages": 900},
                        {"messages": 5}
                    ]},
        "complete": true, "incomplete": []
    })"));

    EXPECT_EQ(stats.userID, "123456");
    EXPECT_EQ(stats.login, "newname");
    EXPECT_EQ(stats.displayName, "NewName");
    ASSERT_EQ(stats.names.size(), 2);
    EXPECT_EQ(stats.names[0].login, "oldname");
    EXPECT_EQ(stats.names[0].displayName, "OldName");
    EXPECT_TRUE(stats.names[0].lastSeenAt.isValid());

    EXPECT_EQ(stats.messages, 4123);
    EXPECT_EQ(stats.importedMessages, 123);
    EXPECT_EQ(stats.firstMessageAt.toMSecsSinceEpoch(), 1641031200000);
    EXPECT_EQ(stats.lastMessageAt.toMSecsSinceEpoch(), 1796119200500);
    EXPECT_EQ(stats.messages24h, 12);
    EXPECT_EQ(stats.messages7d, 80);
    EXPECT_EQ(stats.messages30d, 310);
    EXPECT_EQ(stats.activeDays, 211);

    EXPECT_EQ(stats.timeouts, 3);
    EXPECT_EQ(stats.timeoutSeconds, 1260);
    EXPECT_TRUE(stats.lastTimeoutAt.isValid());
    EXPECT_EQ(stats.lastTimeoutSeconds, 600);
    EXPECT_EQ(stats.bans, 0);
    EXPECT_FALSE(stats.lastBanAt.isValid());
    EXPECT_EQ(stats.deletedMessages, 2);

    // The badge counts every month, a notice only the one it was sent in
    EXPECT_EQ(stats.subMonths, 15);
    EXPECT_EQ(stats.subTier, "Tier 1");
    EXPECT_EQ(stats.subNotices, 14);
    EXPECT_TRUE(stats.firstSubAt.isValid());
    EXPECT_TRUE(stats.lastSubAt.isValid());
    EXPECT_EQ(stats.giftedSubs, 25);
    EXPECT_EQ(stats.receivedGifts, 1);
    EXPECT_EQ(stats.bits, 5200);

    EXPECT_TRUE(stats.firstSeenAt.isValid());
    EXPECT_EQ(stats.otherChannels, 3);
    ASSERT_EQ(stats.topOtherChannels.size(), 1);
    EXPECT_EQ(stats.topOtherChannels[0].login, "otherchannel");
    EXPECT_EQ(stats.topOtherChannels[0].messages, 900);
    EXPECT_TRUE(stats.complete);
}

TEST(ChatArchive, ParseIncompleteUserStats)
{
    // Parts that hit their time limit are null: they must not read as zero
    const auto stats = parseUserStats(json(R"({
        "user_id": null, "login": "someone", "display_name": null,
        "names": [],
        "messages": {"total": null, "live": null, "imported": null,
                     "first_message_at": "2022-01-01T10:00:00Z",
                     "last_message_at": "2022-01-02T10:00:00Z",
                     "last_24h": 0, "last_7d": 0, "last_30d": 0,
                     "active_days": null},
        "moderation": {"timeouts": null, "timeout_seconds_total": null,
                       "last_timeout": null, "bans": null,
                       "last_ban_at": null, "messages_deleted": null},
        "subscription": {"notices": 0, "first_notice_at": null,
                         "last_notice_at": null, "last_notice": null,
                         "badge_months": null, "badge_tier": 3,
                         "gifts_given": null, "gifts_received": 0},
        "bits": {"total": null, "cheers": null},
        "archive": {"first_seen_at": null, "last_seen_at": null,
                    "channels": null, "other_channels": null,
                    "top_other_channels": []},
        "complete": false,
        "incomplete": ["messages.totals", "moderation", "bits"]
    })"));

    EXPECT_EQ(stats.userID, "");
    EXPECT_EQ(stats.login, "someone");
    EXPECT_FALSE(stats.messages.has_value());
    EXPECT_TRUE(stats.firstMessageAt.isValid());
    EXPECT_EQ(stats.messages24h, 0);
    EXPECT_FALSE(stats.activeDays.has_value());
    EXPECT_FALSE(stats.timeouts.has_value());
    EXPECT_FALSE(stats.lastTimeoutAt.isValid());
    EXPECT_FALSE(stats.lastTimeoutSeconds.has_value());
    EXPECT_FALSE(stats.bans.has_value());
    EXPECT_FALSE(stats.subMonths.has_value());
    // No notice to take the tier from, so the badge's is used
    EXPECT_EQ(stats.subTier, "Tier 3");
    EXPECT_EQ(stats.subNotices, 0);
    EXPECT_FALSE(stats.giftedSubs.has_value());
    EXPECT_FALSE(stats.bits.has_value());
    EXPECT_FALSE(stats.otherChannels.has_value());
    EXPECT_TRUE(stats.topOtherChannels.empty());
    EXPECT_FALSE(stats.complete);
}
