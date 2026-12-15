// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/chatarchive/ChatArchiveImpl.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QUrlQuery>

namespace {

using namespace chatterino::chatarchive;

QDateTime parseTime(const QJsonValue &value)
{
    if (!value.isString())
    {
        return {};
    }
    return QDateTime::fromString(value.toString(), Qt::ISODateWithMs);
}

std::optional<qint64> parseCount(const QJsonValue &value)
{
    if (!value.isDouble())
    {
        return std::nullopt;
    }
    return static_cast<qint64>(value.toDouble());
}

QString pathSegment(const QString &value)
{
    return QString::fromLatin1(QUrl::toPercentEncoding(value));
}

}  // namespace

namespace chatterino::chatarchive::detail {

QString normalizeBaseUrl(const QString &input)
{
    auto text = input.trimmed();
    while (text.endsWith('/'))
    {
        text.chop(1);
    }
    const QUrl url(text, QUrl::StrictMode);
    if (!url.isValid() || url.host().isEmpty() ||
        (url.scheme() != "https" && url.scheme() != "http"))
    {
        return {};
    }
    if (!text.endsWith("/api/v1"))
    {
        text += "/api/v1";
    }
    return text;
}

QUrl ircUrl(const QString &baseUrl, const QString &channel,
            const IrcQuery &query)
{
    QUrl url(baseUrl + "/channels/" + pathSegment(channel) + "/irc");
    QUrlQuery urlQuery;
    urlQuery.addQueryItem("limit", QString::number(query.limit));
    if (!query.cursor.isEmpty())
    {
        urlQuery.addQueryItem("cursor",
                              QString::fromLatin1(QUrl::toPercentEncoding(
                                  query.cursor)));
    }
    else if (query.beforeMs)
    {
        urlQuery.addQueryItem("before", QString::number(*query.beforeMs));
    }
    if (query.afterMs)
    {
        urlQuery.addQueryItem("after", QString::number(*query.afterMs));
    }
    if (!query.userID.isEmpty())
    {
        urlQuery.addQueryItem("user_id", query.userID);
    }
    if (!query.userLogin.isEmpty())
    {
        urlQuery.addQueryItem("user_login", query.userLogin.toLower());
    }
    url.setQuery(urlQuery);
    return url;
}

QUrl channelsUrl(const QString &baseUrl)
{
    return {baseUrl + "/channels"};
}

QUrl userStatsUrl(const QString &baseUrl, const QString &channel,
                  const QString &userID, const QString &userLogin)
{
    const auto user =
        userID.isEmpty() ? "login:" + userLogin.toLower() : userID;
    QUrl url(baseUrl + "/channels/" + pathSegment(channel) + "/users/" +
             pathSegment(user));
    if (!userID.isEmpty() && !userLogin.isEmpty())
    {
        QUrlQuery urlQuery;
        urlQuery.addQueryItem("login", userLogin.toLower());
        url.setQuery(urlQuery);
    }
    return url;
}

RawPage parseIrcPage(const QJsonObject &root)
{
    RawPage page;
    const auto messages = root["messages"].toArray();
    page.lines.reserve(messages.size());
    for (const auto &message : messages)
    {
        auto line = message.toString();
        if (!line.isEmpty())
        {
            page.lines.append(std::move(line));
        }
    }
    page.oldestMs = static_cast<qint64>(root["oldest_ts"].toDouble());
    page.newestMs = static_cast<qint64>(root["newest_ts"].toDouble());
    if (!page.lines.isEmpty())
    {
        if (page.oldestMs == 0)
        {
            page.oldestMs = lineTimeMs(page.lines.front());
        }
        if (page.newestMs == 0)
        {
            page.newestMs = lineTimeMs(page.lines.back());
        }
    }
    page.hasMore = root["has_more"].toBool();
    page.prevCursor = root["prev_cursor"].toString();
    if (page.prevCursor.isEmpty())
    {
        // Without a cursor there is no way to ask for the page before
        page.hasMore = false;
    }
    return page;
}

std::vector<ArchivedChannel> parseChannels(const QJsonObject &root)
{
    std::vector<ArchivedChannel> channels;
    const auto rows = root["channels"].toArray();
    channels.reserve(rows.size());
    for (const auto &row : rows)
    {
        const auto object = row.toObject();
        ArchivedChannel channel;
        channel.login = object["channel_login"].toString().toLower();
        if (channel.login.isEmpty())
        {
            continue;
        }
        channel.roomID = object["room_id"].toString();
        for (const auto &alias : object["aliases"].toArray())
        {
            const auto login = alias.toString().toLower();
            if (!login.isEmpty() && login != channel.login)
            {
                channel.aliases.append(login);
            }
        }
        channel.status = object["status"].toString();
        channel.collecting = object["collected"].toBool();
        channel.firstMessageAt = parseTime(object["first_message_at"]);
        channel.lastMessageAt = parseTime(object["last_message_at"]);
        channels.push_back(std::move(channel));
    }
    return channels;
}

UserChannelStats parseUserStats(const QJsonObject &root)
{
    UserChannelStats stats;
    stats.userID = root["user_id"].toString();
    stats.login = root["login"].toString();
    stats.displayName = root["display_name"].toString();
    for (const auto &row : root["names"].toArray())
    {
        const auto object = row.toObject();
        stats.names.push_back({
            .login = object["login"].toString(),
            .displayName = object["display_name"].toString(),
            .firstSeenAt = parseTime(object["first_seen_at"]),
            .lastSeenAt = parseTime(object["last_seen_at"]),
        });
    }

    const auto messages = root["messages"].toObject();
    stats.messages = parseCount(messages["total"]);
    stats.importedMessages = parseCount(messages["imported"]);
    stats.firstMessageAt = parseTime(messages["first_message_at"]);
    stats.lastMessageAt = parseTime(messages["last_message_at"]);
    stats.messages24h = parseCount(messages["last_24h"]);
    stats.messages7d = parseCount(messages["last_7d"]);
    stats.messages30d = parseCount(messages["last_30d"]);
    stats.activeDays = parseCount(messages["active_days"]);

    const auto moderation = root["moderation"].toObject();
    stats.timeouts = parseCount(moderation["timeouts"]);
    stats.timeoutSeconds = parseCount(moderation["timeout_seconds_total"]);
    const auto lastTimeout = moderation["last_timeout"].toObject();
    stats.lastTimeoutAt = parseTime(lastTimeout["at"]);
    stats.lastTimeoutSeconds = parseCount(lastTimeout["duration_s"]);
    stats.bans = parseCount(moderation["bans"]);
    stats.lastBanAt = parseTime(moderation["last_ban_at"]);
    stats.deletedMessages = parseCount(moderation["messages_deleted"]);

    const auto subscription = root["subscription"].toObject();
    const auto lastNotice = subscription["last_notice"].toObject();
    stats.subMonths = parseCount(subscription["badge_months"]);
    if (!stats.subMonths)
    {
        stats.subMonths = parseCount(lastNotice["months"]);
    }
    stats.subTier = lastNotice["tier"].toString();
    if (stats.subTier.isEmpty())
    {
        if (const auto tier = parseCount(subscription["badge_tier"]))
        {
            stats.subTier = QString("Tier %1").arg(*tier);
        }
    }
    stats.subNotices = parseCount(subscription["notices"]);
    stats.firstSubAt = parseTime(subscription["first_notice_at"]);
    stats.lastSubAt = parseTime(subscription["last_notice_at"]);
    stats.giftedSubs = parseCount(subscription["gifts_given"]);
    stats.receivedGifts = parseCount(subscription["gifts_received"]);
    stats.bits = parseCount(root["bits"].toObject()["total"]);

    const auto archive = root["archive"].toObject();
    stats.firstSeenAt = parseTime(archive["first_seen_at"]);
    stats.lastSeenAt = parseTime(archive["last_seen_at"]);
    stats.otherChannels = parseCount(archive["other_channels"]);
    for (const auto &row : archive["top_other_channels"].toArray())
    {
        const auto object = row.toObject();
        const auto login = object["channel_login"].toString();
        if (!login.isEmpty())
        {
            stats.topOtherChannels.push_back({
                .login = login,
                .messages = parseCount(object["messages"]).value_or(0),
            });
        }
    }

    stats.complete = root["complete"].toBool(true);
    return stats;
}

Error parseError(std::optional<int> status, const QByteArray &body,
                 const QString &networkError)
{
    if (!status)
    {
        return {
            .kind = ErrorKind::Unreachable,
            .message = networkError.isEmpty() ? "No response" : networkError,
        };
    }

    const auto error =
        QJsonDocument::fromJson(body).object()["error"].toObject();
    const auto code = error["code"].toString();
    auto message = error["message"].toString();
    if (message.isEmpty())
    {
        message = QString("HTTP %1").arg(*status);
    }

    auto kind = ErrorKind::Other;
    if (*status == 404)
    {
        kind = ErrorKind::NotFound;
    }
    else if (*status == 401 || *status == 403)
    {
        kind = ErrorKind::Unauthorized;
    }
    else if (*status == 429 || code == "busy" || code == "timeout" ||
             code == "unavailable")
    {
        kind = ErrorKind::Busy;
    }
    else if (*status == 502 || *status == 504)
    {
        // The proxy in front of the archive answered, the archive did not
        kind = ErrorKind::Unreachable;
    }
    return {.kind = kind, .message = message};
}

qint64 lineTimeMs(QStringView line)
{
    if (!line.startsWith('@'))
    {
        return 0;
    }
    const auto tagsEnd = line.indexOf(' ');
    const auto tags = line.mid(1, tagsEnd < 0 ? -1 : tagsEnd - 1);

    qint64 sentMs = 0;
    for (const auto tag : tags.split(';'))
    {
        if (tag.startsWith(u"rm-received-ts="))
        {
            return tag.mid(15).toLongLong();
        }
        if (tag.startsWith(u"tmi-sent-ts="))
        {
            sentMs = tag.mid(12).toLongLong();
        }
    }
    return sentMs;
}

}  // namespace chatterino::chatarchive::detail
