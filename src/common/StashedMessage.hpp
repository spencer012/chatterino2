// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QDateTime>
#include <QJsonArray>
#include <QString>

#include <memory>
#include <vector>

namespace chatterino {

struct Message;
using MessagePtr = std::shared_ptr<const Message>;

/// A message that was typed in a split and set aside for later
struct StashedMessage {
    /// What was typed, without the "@user" of a reply
    QString text;
    QDateTime stashedAt;

    /// Set if the message was going to be a reply
    QString replyID;
    QString replyUser;
    /// Not saved. After a restart the message is looked up by its ID.
    MessagePtr replyMessage;

    [[nodiscard]] bool isReply() const
    {
        return !this->replyID.isEmpty();
    }
};

/// The stash of one split, newest first
using Stash = std::vector<StashedMessage>;

QJsonArray stashToJson(const Stash &stash);
Stash stashFromJson(const QJsonArray &array);

}  // namespace chatterino
