// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "providers/chatarchive/ChatArchiveTypes.hpp"

#include <QByteArray>
#include <QDate>
#include <QJsonObject>
#include <QUrl>

#include <vector>

namespace chatterino::chatarchive::detail {

/// Turns what the user typed into the `/api/v1` base URL without a trailing
/// slash. Returns an empty string if @a input is not an http(s) URL.
QString normalizeBaseUrl(const QString &input);

QUrl ircUrl(const QString &baseUrl, const QString &channel,
            const IrcQuery &query);
QUrl channelsUrl(const QString &baseUrl);
QUrl userStatsUrl(const QString &baseUrl, const QString &channel,
                  const QString &userID, const QString &userLogin);

RawPage parseIrcPage(const QJsonObject &root);
std::vector<ArchivedChannel> parseChannels(const QJsonObject &root);
UserChannelStats parseUserStats(const QJsonObject &root);

/// Reads the error out of a failed response.
///
/// @param status HTTP status, empty if the request never got a response
Error parseError(std::optional<int> status, const QByteArray &body,
                 const QString &networkError);

/// The time a recorded line was sent, taken from its tags without parsing the
/// whole line. Returns 0 if the line has no usable time tag.
qint64 lineTimeMs(QStringView line);

}  // namespace chatterino::chatarchive::detail
