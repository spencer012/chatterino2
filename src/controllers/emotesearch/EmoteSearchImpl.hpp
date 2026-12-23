// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QByteArray>
#include <QImage>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

class QIODevice;

/// The parts of the emote search that don't touch the network or the app.
///
/// How the search works: a vision model describes every emote once, the lines
/// of the description are embedded, and a search compares its own embedding
/// with them. A decision model can then reorder the best matches.
namespace chatterino::emotesearch {

/// Embeddings are cut to this many dimensions (the model is trained for it)
constexpr int DIMENSIONS = 512;
/// The most texts sent in one embedding request
constexpr int MAX_EMBED_BATCH = 64;
/// How many of the best matches the decision model gets to see (it takes 255)
constexpr int SHORTLIST = 160;

/// What the vision model wrote about an emote
struct Caption {
    QString what;
    QString pose;
    QString face;
    QString move;
    QString text;
    QString mood;
    QStringList search;

    bool isValid() const
    {
        return !this->what.isEmpty() && !this->search.isEmpty();
    }
};

/// A normalized embedding stored as one byte per dimension
struct Vector {
    QByteArray values;
    /// Multiply the dot product with this to get the cosine similarity
    float scale = 0;
};

/// An emote in the index
struct Entry {
    /// Identifies the picture, the same in every channel
    QString key;
    /// Name the emote had when it was described
    QString name;
    /// Reply of the vision model
    QString caption;
    /// One vector per piece (see `pieces`), the first one is the whole
    /// description. Empty while the emote is not embedded yet.
    std::vector<Vector> vectors;
};
using EntryPtr = std::shared_ptr<const Entry>;

enum class EmbedBackend : std::uint8_t {
    None,
    Local,
    OpenRouter,
};

enum class EmbedMode : std::uint8_t {
    Auto,
    Local,
    OpenRouter,
};

struct BackendState {
    EmbedMode mode = EmbedMode::Auto;
    /// The program and the model exist and starting them didn't just fail
    bool localUsable = false;
    /// The local model is loaded, so its memory is already taken
    bool localLoaded = false;
    /// Free memory of the graphics card, unset if it's not known
    std::optional<qint64> freeVramMb;
    /// Free memory needed before the local model is loaded
    qint64 minFreeVramMb = 4096;
    bool hasKey = false;
};

/// While the local model is loaded, it's unloaded when less than this is free
constexpr qint64 VRAM_LOW_MB = 1024;

/// Where embeddings should be made right now
EmbedBackend chooseBackend(const BackendState &state);
/// Whether a loaded local model should make room for something else
bool shouldUnload(const BackendState &state);

/// Name search: 0 is no match, higher is better
int nameMatch(const QString &name, const QString &query);
/// Indexes of the names that match, best first
std::vector<size_t> matchNames(const QStringList &names, const QString &query);
/// Puts up to `maxFirst` name matches in front of the order the search found
std::vector<size_t> mergeNameMatches(const std::vector<size_t> &nameMatches,
                                     const std::vector<size_t> &found,
                                     size_t maxFirst, size_t limit);

Caption parseCaption(const QString &reply);
/// The texts that are embedded for an emote. The first is the whole
/// description, the others are single lines and phrases.
QStringList pieces(const QString &name, const Caption &caption);

/// Turns the bytes of an emote into the picture for the vision model: stills
/// as they are, animations as a 2x2 sheet with 4 frames spread over the loop.
struct Picture {
    QImage image;
    bool animated = false;
};
std::optional<Picture> renderPicture(const QByteArray &data);
/// JPEG as a data: URL, empty on failure
QString toDataUrl(const QImage &image);

QJsonObject captionRequest(const QString &model, const QString &name,
                           const Picture &picture);
/// The text of a chat completion, empty if there is none
QString parseCompletion(const QJsonObject &reply);

QJsonObject embedRequest(const QString &model, const QStringList &texts,
                         bool isQuery);
/// Reads an embeddings reply (float lists or base64), cut to DIMENSIONS and
/// normalized. Empty unless there are exactly `count` usable vectors.
std::vector<std::vector<float>> parseEmbeddings(const QJsonObject &reply,
                                                qsizetype count);

Vector pack(std::span<const float> values);
float similarity(const Vector &a, std::span<const float> b);

/// Orders the entries by how well they fit the query. Entries without vectors
/// are left out. Returns indexes into `entries`.
std::vector<size_t> rank(const std::vector<EntryPtr> &entries,
                         std::span<const float> query);

/// Asks the decision model which of the shortlisted emotes was described
QJsonObject decisionRequest(const QString &model, const QString &query,
                            const std::vector<EntryPtr> &shortlist);
/// New order of the shortlist (indexes into it). Empty if the reply is unusable.
std::vector<size_t> parseDecision(const QJsonObject &reply, size_t count);

/// Why a request to OpenRouter failed
enum class Failure : std::uint8_t {
    /// Worth another try later (busy, timeout, server error)
    Temporary,
    /// Only this request is the problem
    Request,
    /// Nothing will work until the user does something (key, credits, limit)
    Account,
};
struct FailureInfo {
    Failure kind = Failure::Temporary;
    /// For the user
    QString message;
};
FailureInfo classifyFailure(std::optional<int> status, const QByteArray &body,
                            const QString &networkError);

/// Index file: a header followed by one record per emote. A later record for
/// the same emote replaces the earlier one.
void writeHeader(QIODevice &device);
void writeEntry(QIODevice &device, const Entry &entry);
struct IndexFile {
    std::vector<Entry> entries;
    /// Bytes up to the end of the last complete record. 0 if the file isn't an
    /// index of this version.
    qint64 validSize = 0;
};
IndexFile readIndex(QIODevice &device);

}  // namespace chatterino::emotesearch
