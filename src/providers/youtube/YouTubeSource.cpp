// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/youtube/YouTubeSource.hpp"

#include <QRegularExpression>
#include <QStringBuilder>
#include <QStringList>
#include <QUrlQuery>

namespace {

using namespace chatterino;

constexpr QStringView CHANNEL_PREFIX = u"yt-channel-";
constexpr QStringView VIDEO_PREFIX = u"yt-video-";

bool isHandle(const QString &text)
{
    // Handles can be in most scripts. They can't start or end with punctuation,
    // which also rules out names that Windows can't use for folders.
    static const QRegularExpression regex(
        QRegularExpression::anchoredPattern(
            uR"([\p{L}\p{M}\p{N}_][\p{L}\p{M}\p{N}_.·-]{1,28}[\p{L}\p{M}\p{N}_-])"),
        QRegularExpression::UseUnicodePropertiesOption);
    return regex.match(text).hasMatch();
}

bool isChannelID(const QString &text)
{
    static const QRegularExpression regex(
        QRegularExpression::anchoredPattern(u"UC[A-Za-z0-9_-]{22}"));
    return regex.match(text).hasMatch();
}

bool isVideoID(const QString &text)
{
    static const QRegularExpression regex(
        QRegularExpression::anchoredPattern(u"[A-Za-z0-9_-]{11}"));
    return regex.match(text).hasMatch();
}

std::optional<YouTubeSource> make(YouTubeSource::Kind kind,
                                  const QString &value)
{
    using Kind = YouTubeSource::Kind;

    switch (kind)
    {
        case Kind::Handle:
            if (isHandle(value))
            {
                return YouTubeSource{.kind = kind, .value = value.toLower()};
            }
            break;
        case Kind::ChannelID:
            if (isChannelID(value))
            {
                return YouTubeSource{.kind = kind, .value = value};
            }
            break;
        case Kind::Video:
            if (isVideoID(value))
            {
                return YouTubeSource{.kind = kind, .value = value};
            }
            break;
    }
    return std::nullopt;
}

std::optional<YouTubeSource> fromUrl(const QUrl &url)
{
    using Kind = YouTubeSource::Kind;

    const auto host = url.host().toLower();
    const auto path = url.path().split(u'/', Qt::SkipEmptyParts);
    if (path.isEmpty())
    {
        return std::nullopt;
    }

    if (host == u"youtu.be")
    {
        return make(Kind::Video, path[0]);
    }
    if (host != u"youtube.com" && !host.endsWith(u".youtube.com"))
    {
        return std::nullopt;
    }

    if (path[0].startsWith(u'@'))
    {
        return make(Kind::Handle, path[0].mid(1));
    }
    if (path[0] == u"watch" || path[0] == u"live_chat")
    {
        return make(Kind::Video, QUrlQuery(url).queryItemValue("v"));
    }
    if (path.size() >= 2)
    {
        if (path[0] == u"channel")
        {
            return make(Kind::ChannelID, path[1]);
        }
        // youtube.com/live/<id>, studio.youtube.com/video/<id>/livestreaming
        if (path[0] == u"live" || path[0] == u"video" || path[0] == u"embed")
        {
            return make(Kind::Video, path[1]);
        }
    }
    return std::nullopt;
}

}  // namespace

namespace chatterino {

std::optional<YouTubeSource> YouTubeSource::fromUserInput(const QString &input)
{
    const auto text = input.trimmed();

    if (text.startsWith(u'@'))
    {
        // "@handle", maybe followed by "/live"
        return make(Kind::Handle, text.mid(1).section(u'/', 0, 0));
    }
    if (text.contains(u'/'))
    {
        return fromUrl(QUrl::fromUserInput(text));
    }
    if (isChannelID(text))
    {
        return make(Kind::ChannelID, text);
    }
    return make(Kind::Handle, text);
}

std::optional<YouTubeSource> YouTubeSource::fromChannelName(const QString &name)
{
    if (name.startsWith(u'@'))
    {
        return make(Kind::Handle, name.mid(1));
    }
    if (name.startsWith(CHANNEL_PREFIX))
    {
        return make(Kind::ChannelID, name.mid(CHANNEL_PREFIX.size()));
    }
    if (name.startsWith(VIDEO_PREFIX))
    {
        return make(Kind::Video, name.mid(VIDEO_PREFIX.size()));
    }
    return std::nullopt;
}

QString YouTubeSource::channelName() const
{
    switch (this->kind)
    {
        case Kind::Handle:
            return u'@' % this->value;
        case Kind::ChannelID:
            return CHANNEL_PREFIX % this->value;
        case Kind::Video:
            return VIDEO_PREFIX % this->value;
    }
    return {};
}

QString YouTubeSource::userInput() const
{
    switch (this->kind)
    {
        case Kind::Handle:
            return u'@' % this->value;
        case Kind::ChannelID:
            return this->value;
        case Kind::Video:
            return this->url().toString();
    }
    return {};
}

QUrl YouTubeSource::url() const
{
    switch (this->kind)
    {
        case Kind::Handle:
            return QUrl(u"https://www.youtube.com/@" % this->value);
        case Kind::ChannelID:
            return QUrl(u"https://www.youtube.com/channel/" % this->value);
        case Kind::Video:
            return QUrl(u"https://www.youtube.com/watch?v=" % this->value);
    }
    return {};
}

bool isYouTubeChannelName(QStringView name)
{
    return name.startsWith(u'@') || name.startsWith(CHANNEL_PREFIX) ||
           name.startsWith(VIDEO_PREFIX);
}

}  // namespace chatterino
