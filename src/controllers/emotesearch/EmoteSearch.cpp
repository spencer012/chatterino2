// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/emotesearch/EmoteSearch.hpp"

#include "common/Channel.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "controllers/completion/sources/EmoteSource.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "singletons/Paths.hpp"
#include "singletons/Settings.hpp"
#include "util/PostToThread.hpp"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLockFile>
#include <QPointer>
#include <QStandardPaths>
#include <QtConcurrent>

#include <algorithm>
#include <array>
#include <utility>

namespace chatterino::emotesearch {

using namespace Qt::StringLiterals;

namespace {

const QString OPENROUTER_URL = u"https://openrouter.ai/api/v1"_s;
/// The same model as the local one, so both can share one index
const QString OPENROUTER_EMBED_MODEL = u"nvidia/nemotron-3.5-embed-1b"_s;
const QString LOCAL_MODEL_FILE = u"Nemotron-3.5-Embed-1B-Q8_0.gguf"_s;

constexpr int MAX_ACTIVE_JOBS = 32;
constexpr int MAX_ACTIVE_EMBEDDINGS = 4;
constexpr int MAX_TRIES = 4;
/// Give up on adding emotes after this many failures in a row
constexpr int MAX_FAILURES_IN_A_ROW = 20;

constexpr int LOCAL_WATCH_MS = 2'000;
constexpr int LOCAL_IDLE_MS = 120'000;
constexpr int LOCAL_RETRY_SECS = 300;
/// Then the local model stays off until a restart
constexpr int MAX_LOCAL_FAILURES = 2;

int providerPriority(const QString &provider)
{
    if (provider.startsWith(u"Channel"))
    {
        return 0;
    }
    if (provider.startsWith(u"Local"))
    {
        return 1;
    }
    return provider.startsWith(u"Twitch") ? 2 : 3;
}

NetworkRequest openRouter(const QString &path, const QString &key,
                          const QByteArray &body, int timeoutMs)
{
    return NetworkRequest(QUrl(OPENROUTER_URL + path), NetworkRequestType::Post)
        .header("Authorization", "Bearer " + key.toUtf8())
        .json(body)
        .timeout(timeoutMs)
        .concurrent();
}

QByteArray toBytes(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

FailureInfo failureOf(const NetworkResult &result)
{
    return classifyFailure(result.status(), result.getData(),
                           result.formatError());
}

/// Runs `fn(self)` on the GUI thread if the object still exists by then
void backTo(const QPointer<EmoteSearch> &weak, auto fn)
{
    runInGuiThread([weak, fn = std::move(fn)]() mutable {
        if (auto *self = weak.data())
        {
            fn(self);
        }
    });
}

QString defaultFile(const QStringList &parts)
{
    return QDir::cleanPath(
        QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
        u"/ChatterinoEmoteSearch/"_s + parts.join('/'));
}

}  // namespace

Pool collectEmotes(const Channel *channel)
{
    auto out = std::make_shared<std::vector<Candidate>>();
    if (channel == nullptr)
    {
        return out;
    }

    auto items = completion::channelEmotes(channel);
    std::ranges::stable_sort(items, [](const auto &a, const auto &b) {
        const auto pa = providerPriority(a.providerName);
        const auto pb = providerPriority(b.providerName);
        // The maps are unordered, keep the list the same between searches
        return pa != pb ? pa < pb : a.searchName < b.searchName;
    });

    QSet<QString> seen;
    for (const auto &item : items)
    {
        const auto &images = item.emote->images;
        QString key;
        QString url;
        for (const auto &image :
             {images.getImage1(), images.getImage2(), images.getImage3()})
        {
            if (image && !image->url().string.isEmpty())
            {
                if (key.isEmpty())
                {
                    key = image->url().string;
                }
                url = image->url().string;
            }
        }
        if (key.isEmpty() || seen.contains(key))
        {
            continue;
        }
        seen.insert(key);
        out->push_back({
            .emote = item.emote,
            .provider = item.providerName,
            .key = key,
            .url = url,
        });
    }
    return out;
}

EmoteSearch::EmoteSearch(Settings &settings, const Paths &paths)
    : settings_(settings)
    , directory_(QDir(paths.miscDirectory).filePath(u"emote-search"_s))
{
    QObject::connect(
        &this->local_, &LocalEmbedServer::stateChanged, this, [this] {
            if (this->local_.state() == LocalEmbedServer::State::Starting)
            {
                return;
            }
            // Either it can take them now, or they have to go
            // somewhere else
            for (const auto &fn : std::exchange(this->afterLocalReady_, {}))
            {
                fn();
            }
        });
    QObject::connect(&this->local_, &LocalEmbedServer::failed, this, [this] {
        this->localFailures_++;
        this->localBlockedUntil_ =
            QDateTime::currentDateTimeUtc().addSecs(LOCAL_RETRY_SECS);
    });

    this->localWatch_.setInterval(LOCAL_WATCH_MS);
    QObject::connect(&this->localWatch_, &QTimer::timeout, this,
                     &EmoteSearch::watchLocal);
}

EmoteSearch::~EmoteSearch() = default;

QString EmoteSearch::defaultServerPath()
{
#ifdef Q_OS_WIN
    return defaultFile({u"llama"_s, u"llama-server.exe"_s});
#else
    return defaultFile({u"llama"_s, u"llama-server"_s});
#endif
}

QString EmoteSearch::defaultModelPath()
{
    return defaultFile({u"models"_s, LOCAL_MODEL_FILE});
}

void EmoteSearch::prepare()
{
    this->load();
    if (chooseBackend(this->backendState()) == EmbedBackend::Local)
    {
        this->startLocal();
    }
}

// --- Index file

void EmoteSearch::load()
{
    if (this->loading_ || this->loaded_)
    {
        return;
    }
    this->loading_ = true;

    const auto path = QDir(this->directory_).filePath(u"index.bin"_s);
    std::ignore = QtConcurrent::run([weak = QPointer(this), path] {
        IndexFile index;
        QFile file(path);
        if (file.open(QIODevice::ReadOnly))
        {
            index = readIndex(file);
        }
        backTo(weak, [index = std::move(index)](auto *self) mutable {
            self->onLoaded(std::move(index));
        });
    });
}

void EmoteSearch::onLoaded(IndexFile file)
{
    this->loading_ = false;
    this->loaded_ = true;
    for (auto &entry : file.entries)
    {
        auto key = entry.key;
        this->entries_.insert(key,
                              std::make_shared<const Entry>(std::move(entry)));
    }
    qCDebug(chatterinoEmoteSearch)
        << "Loaded" << this->entries_.size() << "emotes";

    QDir().mkpath(this->directory_);
    const QDir directory(this->directory_);
    const auto path = directory.filePath(u"index.bin"_s);
    this->lock_ =
        std::make_unique<QLockFile>(directory.filePath(u"index.lock"_s));
    this->lock_->setStaleLockTime(0);
    if (this->lock_->tryLock(0))
    {
        if (file.validSize == 0 && QFileInfo(path).size() > 0)
        {
            // From another version. Descriptions cost money, don't delete them.
            const auto backup = directory.filePath(
                u"index-"_s +
                QString::number(QDateTime::currentSecsSinceEpoch()) +
                u".bak"_s);
            QFile::rename(path, backup);
        }
        this->file_.setFileName(path);
        if (this->file_.open(QIODevice::ReadWrite))
        {
            if (file.validSize == 0)
            {
                writeHeader(this->file_);
            }
            else
            {
                // Drops a record that was cut off by a crash
                this->file_.resize(file.validSize);
                this->file_.seek(file.validSize);
            }
            this->file_.flush();
        }
    }
    if (!this->file_.isOpen())
    {
        qCWarning(chatterinoEmoteSearch)
            << "The index can't be written, new emotes are only kept until "
               "Chatterino closes";
    }

    for (const auto &fn : std::exchange(this->afterLoad_, {}))
    {
        fn();
    }
    this->indexChanged();
}

void EmoteSearch::store(Entry entry)
{
    if (this->file_.isOpen())
    {
        writeEntry(this->file_, entry);
        this->file_.flush();
    }
    auto key = entry.key;
    this->entries_.insert(key, std::make_shared<const Entry>(std::move(entry)));
}

// --- Adding emotes

void EmoteSearch::addMissing(const Pool &pool)
{
    if (!this->loaded_)
    {
        this->afterLoad_.emplace_back([this, pool] {
            this->addMissing(pool);
        });
        this->load();
        return;
    }

    this->addingError_.clear();
    this->jobFailures_ = 0;
    this->embedFailures_ = 0;
    const bool hasKey = this->hasApiKey();
    const bool canEmbed = this->canSearch();
    for (const auto &candidate : *pool)
    {
        const auto &key = candidate.key;
        if (this->adding_.contains(key) || this->skipped_.contains(key))
        {
            continue;
        }
        const auto entry = this->entries_.value(key);
        if (!entry)
        {
            if (hasKey)
            {
                this->adding_.insert(key);
                this->jobs_.push_back({
                    .key = key,
                    .name = candidate.emote->name.string,
                    .url = candidate.url,
                });
            }
        }
        else if (entry->vectors.empty() && canEmbed)
        {
            this->adding_.insert(key);
            this->toEmbed_.push_back(key);
        }
    }
    this->pump();
    this->indexChanged();
}

void EmoteSearch::pump()
{
    while (this->activeJobs_ < MAX_ACTIVE_JOBS && !this->jobs_.empty())
    {
        auto job = std::move(this->jobs_.front());
        this->jobs_.pop_front();
        this->activeJobs_++;
        this->describe(job);
    }
    this->pumpEmbeddings();
}

void EmoteSearch::describe(const Job &job)
{
    // The callbacks run on other threads, so they only get copies
    const auto weak = QPointer(this);
    const auto run = this->addingRun_;
    const auto model = this->settings_.emoteSearchCaptionModel.getValue();

    NetworkRequest(QUrl(job.url))
        .timeout(20'000)
        .concurrent()
        .onSuccess([weak, run, job, model](const NetworkResult &result) {
            const auto picture = renderPicture(result.getData());
            QByteArray body;
            if (picture)
            {
                body = toBytes(captionRequest(model, job.name, *picture));
            }
            backTo(weak, [run, job, body](auto *self) {
                if (self->addingRun_ != run)
                {
                    return;
                }
                if (body.isEmpty())
                {
                    self->onJobFailed(
                        job, {.kind = Failure::Request,
                              .message = u"The picture can't be read"_s});
                    return;
                }
                self->requestCaption(job, body);
            });
        })
        .onError([weak, run, job](const NetworkResult &result) {
            FailureInfo failure{
                .kind = result.status().value_or(500) >= 500 ||
                                result.status() == 429
                            ? Failure::Temporary
                            : Failure::Request,
                .message = u"Emotes can't be downloaded ("_s +
                           result.formatError() + u")",
            };
            backTo(weak, [run, job, failure](auto *self) {
                if (self->addingRun_ == run)
                {
                    self->onJobFailed(job, failure);
                }
            });
        })
        .execute();
}

void EmoteSearch::requestCaption(const Job &job, const QByteArray &body)
{
    const auto weak = QPointer(this);
    const auto run = this->addingRun_;

    openRouter(u"/chat/completions"_s, this->apiKey(), body, 90'000)
        .onSuccess([weak, run, job](const NetworkResult &result) {
            const auto reply = parseCompletion(result.parseJson());
            // Not checking the run: this one is paid for
            backTo(weak, [run, job, reply](auto *self) {
                if (parseCaption(reply).isValid())
                {
                    self->onCaption(job, reply, self->addingRun_ == run);
                }
                else if (self->addingRun_ == run)
                {
                    self->onJobFailed(
                        job, {.kind = Failure::Temporary,
                              .message =
                                  u"The vision model gave no usable reply"_s});
                }
            });
        })
        .onError([weak, run, job](const NetworkResult &result) {
            const auto failure = failureOf(result);
            backTo(weak, [run, job, failure](auto *self) {
                if (self->addingRun_ == run)
                {
                    self->onJobFailed(job, failure);
                }
            });
        })
        .execute();
}

void EmoteSearch::onCaption(const Job &job, const QString &reply, bool current)
{
    this->store({
        .key = job.key,
        .name = job.name,
        .caption = reply,
        .vectors = {},
    });
    if (!current)
    {
        // It's embedded the next time emotes are added
        return;
    }
    this->jobFailures_ = 0;
    this->activeJobs_--;
    this->toEmbed_.push_back(job.key);
    this->pump();
}

void EmoteSearch::onJobFailed(Job job, const FailureInfo &failure)
{
    qCDebug(chatterinoEmoteSearch)
        << "Couldn't describe" << job.name << failure.message;

    if (failure.kind == Failure::Account)
    {
        this->stopAdding(failure.message);
        return;
    }
    if (failure.kind == Failure::Temporary)
    {
        if (++this->jobFailures_ >= MAX_FAILURES_IN_A_ROW)
        {
            this->stopAdding(failure.message);
            return;
        }
        if (++job.tries < MAX_TRIES)
        {
            QTimer::singleShot(1000 << job.tries, this,
                               [this, job, run = this->addingRun_] {
                                   if (this->addingRun_ == run)
                                   {
                                       this->describe(job);
                                   }
                               });
            return;
        }
    }

    this->activeJobs_--;
    this->adding_.remove(job.key);
    this->skipped_.insert(job.key);
    this->pump();
    this->indexChanged();
}

void EmoteSearch::pumpEmbeddings()
{
    while (this->activeEmbeddings_ < MAX_ACTIVE_EMBEDDINGS &&
           !this->toEmbed_.empty())
    {
        std::vector<EntryPtr> batch;
        QStringList texts;
        qsizetype used = 0;
        for (const auto &key : this->toEmbed_)
        {
            const auto entry = this->entries_.value(key);
            if (entry)
            {
                const auto own =
                    pieces(entry->name, parseCaption(entry->caption));
                if (texts.size() + own.size() > MAX_EMBED_BATCH)
                {
                    break;
                }
                texts += own;
                batch.push_back(entry);
            }
            used++;
        }
        if (used == qsizetype(this->toEmbed_.size()) && this->activeJobs_ > 0)
        {
            // Not a full batch yet and more is coming
            return;
        }
        this->toEmbed_.erase(this->toEmbed_.begin(),
                             this->toEmbed_.begin() + used);
        if (batch.empty())
        {
            continue;
        }

        this->activeEmbeddings_++;
        this->embed(
            texts, false,
            [this, batch, run = this->addingRun_](const Embedded &embedded) {
                if (this->addingRun_ != run)
                {
                    return;
                }
                this->activeEmbeddings_--;

                if (embedded.vectors.empty())
                {
                    if (embedded.failure.kind == Failure::Account ||
                        ++this->embedFailures_ >= MAX_TRIES)
                    {
                        this->stopAdding(embedded.failure.message);
                        return;
                    }
                    for (const auto &entry : batch)
                    {
                        this->toEmbed_.push_back(entry->key);
                    }
                    QTimer::singleShot(2000, this, [this] {
                        this->pump();
                    });
                    return;
                }

                this->embedFailures_ = 0;
                size_t next = 0;
                for (const auto &entry : batch)
                {
                    auto updated = *entry;
                    const auto count =
                        size_t(pieces(entry->name, parseCaption(entry->caption))
                                   .size());
                    for (size_t i = 0; i < count; i++)
                    {
                        updated.vectors.push_back(
                            pack(embedded.vectors[next + i]));
                    }
                    next += count;
                    this->adding_.remove(entry->key);
                    this->store(std::move(updated));
                }
                this->pump();
                this->indexChanged();
            });
    }
}

void EmoteSearch::stopAdding(const QString &reason)
{
    qCWarning(chatterinoEmoteSearch) << "Stopped adding emotes:" << reason;
    this->addingRun_++;
    this->jobs_.clear();
    this->toEmbed_.clear();
    this->adding_.clear();
    this->activeJobs_ = 0;
    this->activeEmbeddings_ = 0;
    this->addingError_ = reason;
    this->indexChanged();
}

size_t EmoteSearch::countIndexed(const Pool &pool) const
{
    return size_t(std::ranges::count_if(*pool, [this](const auto &candidate) {
        const auto it = this->entries_.constFind(candidate.key);
        return it != this->entries_.constEnd() && !(*it)->vectors.empty();
    }));
}

bool EmoteSearch::isAdding() const
{
    return this->loading_ || !this->adding_.isEmpty();
}

const QString &EmoteSearch::addingError() const
{
    return this->addingError_;
}

bool EmoteSearch::hasApiKey() const
{
    return !this->apiKey().isEmpty();
}

bool EmoteSearch::canSearch() const
{
    return chooseBackend(this->backendState()) != EmbedBackend::None;
}

// --- Embeddings

QString EmoteSearch::apiKey() const
{
    return this->settings_.emoteSearchOpenRouterKey.getValue().trimmed();
}

BackendState EmoteSearch::backendState() const
{
    auto program = this->settings_.emoteSearchServerPath.getValue().trimmed();
    auto model = this->settings_.emoteSearchModelPath.getValue().trimmed();
    if (program.isEmpty())
    {
        program = defaultServerPath();
    }
    if (model.isEmpty())
    {
        model = defaultModelPath();
    }

    BackendState state{
        .localLoaded = this->local_.state() != LocalEmbedServer::State::Stopped,
        .minFreeVramMb = this->settings_.emoteSearchMinFreeVram.getValue(),
        .hasKey = this->hasApiKey(),
    };
    switch (this->settings_.emoteSearchBackend.getEnum())
    {
        case EmoteSearchBackend::Local:
            state.mode = EmbedMode::Local;
            break;
        case EmoteSearchBackend::OpenRouter:
            state.mode = EmbedMode::OpenRouter;
            break;
        case EmoteSearchBackend::Auto:
            state.mode = EmbedMode::Auto;
            break;
    }
    state.localUsable =
        this->localFailures_ < MAX_LOCAL_FAILURES &&
        (!this->localBlockedUntil_.isValid() ||
         this->localBlockedUntil_ < QDateTime::currentDateTimeUtc()) &&
        QFileInfo(program).isFile() && QFileInfo(model).isFile();
    if (state.mode == EmbedMode::Auto && state.localUsable)
    {
        state.freeVramMb = freeVramMb();
    }
    return state;
}

void EmoteSearch::startLocal()
{
    this->localUsed_.start();
    if (this->local_.state() != LocalEmbedServer::State::Stopped)
    {
        return;
    }
    auto program = this->settings_.emoteSearchServerPath.getValue().trimmed();
    auto model = this->settings_.emoteSearchModelPath.getValue().trimmed();
    this->localWatch_.start();
    this->local_.start(program.isEmpty() ? defaultServerPath() : program,
                       model.isEmpty() ? defaultModelPath() : model);
}

void EmoteSearch::watchLocal()
{
    if (this->local_.state() == LocalEmbedServer::State::Stopped)
    {
        this->localWatch_.stop();
        return;
    }
    if (shouldUnload(this->backendState()))
    {
        qCDebug(chatterinoEmoteSearch)
            << "Something else needs the graphics memory";
        this->local_.stop();
    }
    else if (this->localUsed_.elapsed() > LOCAL_IDLE_MS)
    {
        this->local_.stop();
    }
}

void EmoteSearch::embed(const QStringList &texts, bool isQuery,
                        EmbedCallback done)
{
    const auto state = this->backendState();
    if (shouldUnload(state))
    {
        this->local_.stop();
    }

    switch (chooseBackend(state))
    {
        case EmbedBackend::Local: {
            this->startLocal();
            if (this->local_.state() == LocalEmbedServer::State::Ready)
            {
                this->embedLocal(texts, isQuery, std::move(done));
            }
            else if (state.hasKey && state.mode == EmbedMode::Auto)
            {
                // Don't make anyone wait while it loads
                this->embedOpenRouter(texts, isQuery, std::move(done));
            }
            else
            {
                this->afterLocalReady_.emplace_back(
                    [this, texts, isQuery, done = std::move(done)] {
                        this->embed(texts, isQuery, done);
                    });
            }
            return;
        }
        case EmbedBackend::OpenRouter:
            this->embedOpenRouter(texts, isQuery, std::move(done));
            return;
        case EmbedBackend::None:
            break;
    }

    done({.failure = {
              .kind = Failure::Account,
              .message = state.mode == EmbedMode::Local
                             ? u"The local model can't be used"_s
                             : u"There is no OpenRouter API key"_s,
          }});
}

void EmoteSearch::embedLocal(const QStringList &texts, bool isQuery,
                             EmbedCallback done)
{
    this->local_.embed(
        embedRequest(u"local"_s, texts, isQuery),
        [this, texts, isQuery,
         done = std::move(done)](const std::optional<QByteArray> &reply) {
            Vectors vectors;
            if (reply)
            {
                vectors = parseEmbeddings(
                    QJsonDocument::fromJson(*reply).object(), texts.size());
            }
            if (vectors.empty())
            {
                if (this->local_.state() == LocalEmbedServer::State::Ready)
                {
                    // It runs but doesn't work
                    this->local_.stop();
                    this->localFailures_++;
                    this->localBlockedUntil_ =
                        QDateTime::currentDateTimeUtc().addSecs(
                            LOCAL_RETRY_SECS);
                }
                this->embed(texts, isQuery, done);
                return;
            }
            this->localFailures_ = 0;
            this->localUsed_.start();
            done({
                .vectors = std::move(vectors),
                .backend = EmbedBackend::Local,
            });
        });
}

void EmoteSearch::embedOpenRouter(const QStringList &texts, bool isQuery,
                                  EmbedCallback done)
{
    const auto weak = QPointer(this);
    const auto count = texts.size();
    openRouter(u"/embeddings"_s, this->apiKey(),
               toBytes(embedRequest(OPENROUTER_EMBED_MODEL, texts, isQuery)),
               isQuery ? 10'000 : 60'000)
        .onSuccess([weak, count, done](const NetworkResult &result) {
            auto vectors = parseEmbeddings(result.parseJson(), count);
            backTo(weak, [vectors = std::move(vectors), done](auto *) {
                done({
                    .vectors = vectors,
                    .backend = EmbedBackend::OpenRouter,
                    .failure = {.message =
                                    u"OpenRouter gave no usable reply"_s},
                });
            });
        })
        .onError([weak, done](const NetworkResult &result) {
            const auto failure = failureOf(result);
            backTo(weak, [failure, done](auto *) {
                done({.failure = failure});
            });
        })
        .execute();
}

// --- Searching

void EmoteSearch::cancelSearch()
{
    this->searchGeneration_++;
}

void EmoteSearch::search(const QString &query, const Pool &pool,
                         std::function<void(Results)> callback)
{
    const auto generation = ++this->searchGeneration_;
    if (!this->loaded_)
    {
        this->afterLoad_.emplace_back(
            [this, generation, query, pool, callback] {
                if (this->searchGeneration_ == generation)
                {
                    this->search(query, pool, callback);
                }
            });
        this->load();
        return;
    }

    if (query == this->lastQuery_ && !this->lastQueryVector_.empty())
    {
        this->rankPool(generation, query, pool, this->lastQueryBackend_,
                       std::move(callback));
        return;
    }

    this->embed({query}, true,
                [this, generation, query, pool,
                 callback = std::move(callback)](const Embedded &embedded) {
                    if (this->searchGeneration_ != generation)
                    {
                        return;
                    }
                    if (embedded.vectors.empty())
                    {
                        callback({.error = embedded.failure.message});
                        return;
                    }
                    this->lastQuery_ = query;
                    this->lastQueryVector_ = embedded.vectors.front();
                    this->lastQueryBackend_ = embedded.backend;
                    this->rankPool(generation, query, pool, embedded.backend,
                                   callback);
                });
}

void EmoteSearch::rankPool(quint64 generation, const QString &query,
                           const Pool &pool, EmbedBackend backend,
                           std::function<void(Results)> callback)
{
    std::vector<EntryPtr> entries;
    std::vector<size_t> poolIndexes;
    for (size_t i = 0; i < pool->size(); i++)
    {
        auto entry = this->entries_.value((*pool)[i].key);
        if (entry && !entry->vectors.empty())
        {
            entries.push_back(std::move(entry));
            poolIndexes.push_back(i);
        }
    }

    std::ignore = QtConcurrent::run([weak = QPointer(this), generation, query,
                                     backend, callback = std::move(callback),
                                     entries = std::move(entries),
                                     poolIndexes = std::move(poolIndexes),
                                     vector = this->lastQueryVector_] {
        Results results{.backend = backend};
        std::vector<EntryPtr> shortlist;
        for (const auto i : rank(entries, vector))
        {
            results.order.push_back(poolIndexes[i]);
            if (shortlist.size() < size_t(SHORTLIST))
            {
                shortlist.push_back(entries[i]);
            }
        }
        backTo(weak, [=](auto *self) mutable {
            if (self->searchGeneration_ != generation)
            {
                return;
            }
            results.more = shortlist.size() >= 2 && self->hasApiKey() &&
                           self->settings_.emoteSearchRerank.getValue();
            callback(results);
            if (results.more && self->searchGeneration_ == generation)
            {
                self->decide(generation, query, std::move(shortlist),
                             std::move(results), std::move(callback));
            }
        });
    });
}

void EmoteSearch::decide(quint64 generation, const QString &query,
                         std::vector<EntryPtr> shortlist, Results results,
                         std::function<void(Results)> callback)
{
    const auto weak = QPointer(this);
    const auto count = shortlist.size();
    const auto body = toBytes(decisionRequest(
        this->settings_.emoteSearchDecisionModel.getValue(), query, shortlist));
    results.more = false;

    openRouter(u"/decisions"_s, this->apiKey(), body, 8'000)
        .onSuccess([=](const NetworkResult &result) {
            const auto order = parseDecision(result.parseJson(), count);
            auto reordered = results;
            for (size_t i = 0; i < order.size(); i++)
            {
                reordered.order[i] = results.order[order[i]];
            }
            backTo(weak, [=](auto *self) {
                if (self->searchGeneration_ == generation)
                {
                    callback(reordered);
                }
            });
        })
        .onError([=](const NetworkResult &result) {
            // The order from before is still good
            const auto failure = failureOf(result);
            backTo(weak, [=](auto *self) {
                qCWarning(chatterinoEmoteSearch)
                    << "Couldn't refine the results:" << failure.message;
                if (self->searchGeneration_ == generation)
                {
                    auto unrefined = results;
                    if (failure.kind == Failure::Account)
                    {
                        unrefined.error = failure.message;
                    }
                    callback(unrefined);
                }
            });
        })
        .execute();
}

}  // namespace chatterino::emotesearch
