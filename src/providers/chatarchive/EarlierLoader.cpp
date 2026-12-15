// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/chatarchive/EarlierLoader.hpp"

#include "common/Channel.hpp"
#include "messages/Message.hpp"
#include "providers/chatarchive/ChatArchive.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "util/Helpers.hpp"

#include <algorithm>
#include <unordered_set>

namespace {

using namespace chatterino;

constexpr int PAGE_LINES = 5000;
constexpr size_t STANDARD_MAX_LINES = 5000;
constexpr size_t STANDARD_MIN_LINES = 200;
constexpr qint64 STANDARD_SPAN_MS = 15LL * 60 * 1000;
/// How many of the oldest loaded messages are checked for the anchor and
/// compared against the first page to drop duplicates
constexpr size_t BOUNDARY_MESSAGES = 256;

/// Whether the message has the time it was sent at.
///
/// Date lines and client messages ("joined channel") carry the time they were
/// created at, which says nothing about how far back the history reaches.
bool hasChatTime(const Message &message)
{
    if (!message.timestamp.isValid())
    {
        return false;
    }
    return !message.id.isEmpty() || !message.flags.has(MessageFlag::System) ||
           message.flags.has(MessageFlag::Timeout);
}

size_t freeSpace(const Channel &channel)
{
    const auto limit = channel.messageLimit();
    const auto count = channel.countMessages();
    return count >= limit ? 0 : limit - count;
}

}  // namespace

namespace chatterino::chatarchive {

EarlierLoader::EarlierLoader(std::weak_ptr<TwitchChannel> source,
                             std::weak_ptr<Channel> target)
    : source_(std::move(source))
    , target_(std::move(target))
{
}

void EarlierLoader::setUser(const QString &userID, const QString &userLogin)
{
    this->userID_ = userID;
    this->userLogin_ = userLogin;
}

void EarlierLoader::reset(std::weak_ptr<Channel> target)
{
    this->generation_++;
    this->target_ = std::move(target);
    this->loading_ = false;
    this->exhausted_ = false;
    this->status_.clear();
    this->stateChanged.invoke();
}

EarlierState EarlierLoader::state() const
{
    EarlierState state{
        .available = true,
        .loading = this->loading_,
        .exhausted = this->exhausted_,
        .status = this->status_,
    };
    if (auto target = this->target_.lock())
    {
        state.full = freeSpace(*target) == 0;
        for (const auto &message : target->getOldestMessages(BOUNDARY_MESSAGES))
        {
            if (hasChatTime(*message))
            {
                state.oldest = message->timestamp;
                break;
            }
        }
    }
    return state;
}

void EarlierLoader::load(const EarlierAmount &amount)
{
    if (this->loading_)
    {
        return;
    }
    auto target = this->target_.lock();
    auto source = this->source_.lock();
    if (!target || !source)
    {
        return;
    }

    const auto space = freeSpace(*target);
    if (space == 0)
    {
        this->finish(QString("Message limit reached (%1)")
                         .arg(localizeNumbers(target->messageLimit())));
        return;
    }

    Operation operation;
    auto baseMs = QDateTime::currentMSecsSinceEpoch();
    for (const auto &message : target->getOldestMessages(BOUNDARY_MESSAGES))
    {
        if (hasChatTime(*message))
        {
            baseMs = message->timestamp.toMSecsSinceEpoch();
            // Lines sent in the same millisecond as the oldest message are
            // asked for again, the ones we have are dropped by their id.
            // A timeout or ban has no id, so it is not asked for again.
            operation.beforeMs = message->id.isEmpty() ? baseMs : baseMs + 1;
            break;
        }
    }

    switch (amount.kind)
    {
        case EarlierAmount::Kind::Standard:
            operation.windowStartMs = baseMs - STANDARD_SPAN_MS;
            operation.maxLines = std::min(STANDARD_MAX_LINES, space);
            operation.minLines = std::min(STANDARD_MIN_LINES, space);
            break;
        case EarlierAmount::Kind::Minutes:
            operation.windowStartMs =
                baseMs - static_cast<qint64>(amount.minutes) * 60 * 1000;
            operation.maxLines = space;
            break;
        case EarlierAmount::Kind::Since:
            operation.windowStartMs = amount.since.toMSecsSinceEpoch();
            operation.maxLines = space;
            if (*operation.windowStartMs >= baseMs)
            {
                this->finish("Already loaded that far back");
                return;
            }
            break;
        case EarlierAmount::Kind::Fill:
            operation.maxLines = space;
            break;
    }

    this->operation_ = operation;
    this->loading_ = true;
    this->status_ = "Loading earlier messages...";
    this->stateChanged.invoke();
    this->requestPage();
}

void EarlierLoader::cancel()
{
    if (!this->loading_)
    {
        return;
    }
    this->generation_++;
    this->finish(
        this->operation_.addedMessages == 0
            ? QString("Stopped loading")
            : QString("Stopped after %1 messages")
                  .arg(localizeNumbers(this->operation_.addedMessages)));
}

void EarlierLoader::requestPage()
{
    auto source = this->source_.lock();
    if (!source)
    {
        this->finish({});
        return;
    }

    const auto &operation = this->operation_;
    IrcQuery query;
    query.limit = static_cast<int>(
        std::min<size_t>(PAGE_LINES,
                         operation.maxLines - operation.loadedLines));
    query.cursor = operation.cursor;
    query.beforeMs = operation.beforeMs;
    query.afterMs = operation.windowStartMs;
    query.userID = this->userID_;
    query.userLogin = this->userLogin_;

    std::weak_ptr<bool> alive = this->alive_;
    const auto generation = this->generation_;
    fetchIrc(
        source->getName(), query, Priority::Interactive,
        [this, alive, generation](RawPage page) {
            if (alive.expired() || generation != this->generation_)
            {
                return;
            }
            this->onPage(std::move(page));
        },
        [this, alive, generation](const Error &error) {
            if (alive.expired() || generation != this->generation_)
            {
                return;
            }
            auto text = describeError(error);
            if (!text.isEmpty())
            {
                text[0] = text[0].toUpper();
            }
            this->finish(text);
        });
}

void EarlierLoader::onPage(RawPage page)
{
    auto target = this->target_.lock();
    auto source = this->source_.lock();
    if (!target || !source)
    {
        this->finish({});
        return;
    }

    // What is at the top of the channel right now: the day its first message
    // is from and, for the page next to it, the ids already loaded
    BuildOptions options;
    auto skip = std::make_shared<std::unordered_set<QString>>();
    for (const auto &message : target->getOldestMessages(BOUNDARY_MESSAGES))
    {
        if (!options.dateAfter.isValid() && hasChatTime(*message))
        {
            options.dateAfter = message->timestamp.date();
        }
        if (this->operation_.firstPage && !message->id.isEmpty())
        {
            skip->insert(message->id);
        }
    }
    options.skipIDs = std::move(skip);
    this->operation_.firstPage = false;

    const auto lineCount = static_cast<size_t>(page.lines.size());
    const auto hasMore = page.hasMore;
    const auto prevCursor = page.prevCursor;

    std::weak_ptr<bool> alive = this->alive_;
    const auto generation = this->generation_;
    buildMessages(
        std::move(page.lines), this->source_, std::move(options),
        [this, alive, generation, lineCount, hasMore,
         prevCursor](BuiltMessages built) {
            if (alive.expired() || generation != this->generation_)
            {
                return;
            }
            auto target = this->target_.lock();
            if (!target)
            {
                this->finish({});
                return;
            }

            auto &operation = this->operation_;
            const auto before = target->countMessages();
            if (!built.messages.empty())
            {
                target->addMessagesAtStart(built.messages);
            }
            operation.addedMessages += target->countMessages() - before;
            operation.loadedLines += lineCount;
            operation.cursor = prevCursor;

            const auto added = localizeNumbers(operation.addedMessages);
            if (freeSpace(*target) == 0)
            {
                this->finish(
                    QString("Loaded %1 messages, message limit reached "
                            "(%2)")
                        .arg(added, localizeNumbers(target->messageLimit())));
                return;
            }
            if (hasMore && operation.loadedLines < operation.maxLines)
            {
                this->requestPage();
                return;
            }
            if (!hasMore && operation.windowStartMs &&
                operation.loadedLines < operation.minLines)
            {
                // A quiet chat: reach past the time span for a few messages
                operation.beforeMs = operation.windowStartMs;
                operation.windowStartMs.reset();
                operation.cursor.clear();
                operation.maxLines = operation.minLines;
                this->requestPage();
                return;
            }

            if (!hasMore && !operation.windowStartMs)
            {
                this->exhausted_ = true;
            }
            if (operation.addedMessages == 0)
            {
                this->finish(this->exhausted_
                                 ? "No earlier messages in the archive"
                                 : "No messages in that time span");
                return;
            }
            this->finish(QString("Loaded %1 messages").arg(added));
        });
}

void EarlierLoader::finish(const QString &status)
{
    this->loading_ = false;
    this->status_ = status;
    this->stateChanged.invoke();
}

}  // namespace chatterino::chatarchive
