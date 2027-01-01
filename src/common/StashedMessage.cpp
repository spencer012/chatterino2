// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/StashedMessage.hpp"

#include <QJsonObject>

namespace chatterino {

using namespace Qt::StringLiterals;

QJsonArray stashToJson(const Stash &stash)
{
    QJsonArray array;
    for (const auto &message : stash)
    {
        QJsonObject obj{
            {"text"_L1, message.text},
            {"stashedAt"_L1,
             message.stashedAt.toUTC().toString(Qt::ISODateWithMs)},
        };
        if (message.isReply())
        {
            obj.insert("replyID"_L1, message.replyID);
            obj.insert("replyUser"_L1, message.replyUser);
        }
        array.append(obj);
    }
    return array;
}

Stash stashFromJson(const QJsonArray &array)
{
    Stash stash;
    for (const auto value : array)
    {
        const auto obj = value.toObject();
        StashedMessage message{
            .text = obj["text"_L1].toString(),
            .stashedAt = QDateTime::fromString(obj["stashedAt"_L1].toString(),
                                               Qt::ISODateWithMs),
            .replyID = obj["replyID"_L1].toString(),
            .replyUser = obj["replyUser"_L1].toString(),
            .replyMessage = nullptr,
        };
        if (!message.text.trimmed().isEmpty())
        {
            stash.push_back(std::move(message));
        }
    }
    return stash;
}

}  // namespace chatterino
