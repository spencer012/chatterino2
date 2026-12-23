// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "controllers/emotesearch/EmoteSearchImpl.hpp"
#include "controllers/emotesearch/LocalEmbedServer.hpp"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

class QLockFile;

namespace chatterino {

class Channel;
class Paths;
class Settings;
struct Emote;
using EmotePtr = std::shared_ptr<const Emote>;

}  // namespace chatterino

namespace chatterino::emotesearch {

/// An emote that can be used in a channel
struct Candidate {
    EmotePtr emote;
    /// e.g. "Channel 7TV"
    QString provider;
    /// See Entry::key
    QString key;
    /// The picture to describe
    QString url;
};
using Pool = std::shared_ptr<const std::vector<Candidate>>;

/// Every emote the current user can use in the channel, each picture once
Pool collectEmotes(const Channel *channel);

struct Results {
    /// Indexes into the pool, best first
    std::vector<size_t> order;
    /// Whether a better order is still on its way
    bool more = false;
    /// Where the query was embedded
    EmbedBackend backend = EmbedBackend::None;
    /// Why the search failed, for the user
    QString error;
};

/// Finds emotes by a description of what they look like. GUI thread only.
class EmoteSearch : public QObject
{
    Q_OBJECT

public:
    EmoteSearch(Settings &settings, const Paths &paths);
    ~EmoteSearch() override;

    /// The search is about to be used: loads the index and, if there's room
    /// for it, the local model.
    void prepare();

    /// Describes and embeds the emotes that aren't in the index yet
    void addMissing(const Pool &pool);

    /// Searches the emotes of the pool that are in the index. The callback runs
    /// once, or twice if the first results get reordered. A new search
    /// cancels the previous one.
    void search(const QString &query, const Pool &pool,
                std::function<void(Results)> callback);
    void cancelSearch();

    /// How many emotes of the pool can be found by description
    size_t countIndexed(const Pool &pool) const;
    /// Whether emotes are being added
    bool isAdding() const;
    /// Why adding emotes stopped, empty if it didn't
    const QString &addingError() const;
    bool hasApiKey() const;
    /// Whether anything can embed a query right now
    bool canSearch() const;

    static QString defaultServerPath();
    static QString defaultModelPath();

Q_SIGNALS:
    /// Emotes were added, or adding started or stopped
    void indexChanged();

private:
    struct Job {
        QString key;
        QString name;
        QString url;
        int tries = 0;
    };
    using Vectors = std::vector<std::vector<float>>;
    struct Embedded {
        Vectors vectors;
        EmbedBackend backend = EmbedBackend::None;
        FailureInfo failure;
    };
    using EmbedCallback = std::function<void(Embedded)>;

    void load();
    void onLoaded(IndexFile file);
    void store(Entry entry);

    void pump();
    void describe(const Job &job);
    void requestCaption(const Job &job, const QByteArray &body);
    /// `current` is unset if adding was stopped in the meantime
    void onCaption(const Job &job, const QString &reply, bool current);
    void onJobFailed(Job job, const FailureInfo &failure);
    void pumpEmbeddings();
    void stopAdding(const QString &reason);

    BackendState backendState() const;
    QString apiKey() const;
    void startLocal();
    void watchLocal();
    void embed(const QStringList &texts, bool isQuery, EmbedCallback done);
    void embedLocal(const QStringList &texts, bool isQuery, EmbedCallback done);
    void embedOpenRouter(const QStringList &texts, bool isQuery,
                         EmbedCallback done);

    void rankPool(quint64 generation, const QString &query, const Pool &pool,
                  EmbedBackend backend, std::function<void(Results)> callback);
    void decide(quint64 generation, const QString &query,
                std::vector<EntryPtr> shortlist, Results results,
                std::function<void(Results)> callback);

    Settings &settings_;
    const QString directory_;

    bool loading_ = false;
    bool loaded_ = false;
    std::vector<std::function<void()>> afterLoad_;
    QHash<QString, EntryPtr> entries_;
    std::unique_ptr<QLockFile> lock_;
    QFile file_;

    std::deque<Job> jobs_;
    /// Jobs being worked on, including those waiting for another try
    int activeJobs_ = 0;
    std::deque<QString> toEmbed_;
    int activeEmbeddings_ = 0;
    int embedFailures_ = 0;
    /// Failures in a row
    int jobFailures_ = 0;
    /// Everything queued or being worked on
    QSet<QString> adding_;
    QSet<QString> skipped_;
    QString addingError_;
    /// Raised when adding stops, so that late replies are recognized
    quint64 addingRun_ = 0;

    LocalEmbedServer local_;
    std::vector<std::function<void()>> afterLocalReady_;
    QTimer localWatch_;
    QElapsedTimer localUsed_;
    int localFailures_ = 0;
    QDateTime localBlockedUntil_;

    quint64 searchGeneration_ = 0;
    QString lastQuery_;
    std::vector<float> lastQueryVector_;
    EmbedBackend lastQueryBackend_ = EmbedBackend::None;
};

}  // namespace chatterino::emotesearch
