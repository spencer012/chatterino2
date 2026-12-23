// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/emotesearch/EmoteSearchImpl.hpp"

#include <QBuffer>
#include <QDataStream>
#include <QImageReader>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QRegularExpression>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_set>

namespace chatterino::emotesearch {

using namespace Qt::StringLiterals;

namespace {

constexpr quint32 INDEX_MAGIC = 0x43454D53;  // "CEMS"
/// Raise this when the prompt, the pieces or the embedding model change
constexpr quint32 INDEX_VERSION = 1;
constexpr qsizetype MAX_RECORD_SIZE = 1024 * 1024;

constexpr int STILL_SIZE = 448;
constexpr int FRAME_SIZE = 392;
constexpr int SHEET_FRAMES = 4;

const QString CAPTION_SYSTEM =
    u"You index chat emotes (Twitch, 7TV, BTTV, FFZ) so that people who "
    "forgot an emote's name can find it by typing what they remember seeing. "
    "Reply with only the requested lines."_s;

QString captionPrompt(const QString &name, bool animated)
{
    // Not using arg(): emote names can contain anything
    return u"Emote name: \""_s + name +
           u"\" (can be slang or unrelated to the picture)."_s +
           (animated ? u" The picture shows 4 frames of one animation in "
                       "reading order; treat them as ONE moving emote."_s
                     : QString()) +
           uR"(
First look closely at the hands, paws and fingers: where they are, whether fingers point (and at what, e.g. at each other, at the viewer, up), whether they touch, hold, cover or wave.
Then write exactly these lines, in plain everyday words:
WHAT: who or what it is, with colours and clothes; name the character, meme, person or show if you recognise it
POSE: what the hands, fingers, arms and body are doing
FACE: expression and eyes, mouth, blush, tears
MOVE: what moves)"_s +
           (animated ? QString() : u" (write: still image)"_s) + uR"(
TEXT: any text visible in the picture, or none
MOOD: feeling and when chatters use it
SEARCH: 8 different short phrases (2-7 words) someone might type to find it, separated by " | ". Cover the subject, the hand or finger pose, the action, the look and the mood; do not use the emote name)"_s;
}

QImage fitted(const QImage &frame, int size)
{
    QImage out(size, size, QImage::Format_RGB32);
    out.fill(QColor(128, 128, 128));

    auto scaled =
        frame.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QPainter painter(&out);
    painter.drawImage((size - scaled.width()) / 2, (size - scaled.height()) / 2,
                      scaled);
    return out;
}

/// Letters and digits only, lower case
QString squashed(const QString &text)
{
    QString out;
    out.reserve(text.size());
    for (const auto c : text)
    {
        if (c.isLetterOrNumber())
        {
            out.append(c.toLower());
        }
    }
    return out;
}

void normalize(std::vector<float> &values)
{
    double sum = 0;
    for (const auto v : values)
    {
        sum += double(v) * double(v);
    }
    if (!(sum > 0) || !std::isfinite(sum))
    {
        values.clear();
        return;
    }
    const auto factor = float(1.0 / std::sqrt(sum));
    for (auto &v : values)
    {
        v *= factor;
    }
}

/// What the decision model reads about an emote
QString decisionText(const Caption &caption)
{
    return QStringList{
        caption.what,
        caption.pose,
        caption.face,
        caption.move,
        u"text: "_s + (caption.text.isEmpty() ? u"none"_s : caption.text),
        caption.search.join(u" | "_s),
    }
        .join(u" | "_s)
        .left(700);
}

}  // namespace

EmbedBackend chooseBackend(const BackendState &state)
{
    if (state.mode == EmbedMode::Local)
    {
        return state.localUsable ? EmbedBackend::Local : EmbedBackend::None;
    }

    if (state.mode == EmbedMode::Auto && state.localUsable &&
        state.freeVramMb &&
        *state.freeVramMb >=
            (state.localLoaded ? VRAM_LOW_MB : state.minFreeVramMb))
    {
        return EmbedBackend::Local;
    }

    return state.hasKey ? EmbedBackend::OpenRouter : EmbedBackend::None;
}

bool shouldUnload(const BackendState &state)
{
    if (!state.localLoaded)
    {
        return false;
    }
    if (state.mode == EmbedMode::Local)
    {
        return false;
    }
    return state.mode == EmbedMode::OpenRouter || !state.freeVramMb ||
           *state.freeVramMb < VRAM_LOW_MB;
}

int nameMatch(const QString &name, const QString &query)
{
    const auto q = squashed(query);
    if (q.size() < 2)
    {
        return 0;
    }
    const auto n = squashed(name);
    if (n == q)
    {
        return 3;
    }
    if (n.startsWith(q))
    {
        return 2;
    }
    return n.contains(q) ? 1 : 0;
}

std::vector<size_t> matchNames(const QStringList &names, const QString &query)
{
    std::vector<std::pair<int, size_t>> matches;
    for (qsizetype i = 0; i < names.size(); i++)
    {
        if (const auto score = nameMatch(names[i], query))
        {
            matches.emplace_back(score, size_t(i));
        }
    }
    std::ranges::stable_sort(matches, [&](const auto &a, const auto &b) {
        if (a.first != b.first)
        {
            return a.first > b.first;
        }
        return names[qsizetype(a.second)].size() <
               names[qsizetype(b.second)].size();
    });

    std::vector<size_t> out;
    out.reserve(matches.size());
    for (const auto &[score, i] : matches)
    {
        out.push_back(i);
    }
    return out;
}

std::vector<size_t> mergeNameMatches(const std::vector<size_t> &nameMatches,
                                     const std::vector<size_t> &found,
                                     size_t maxFirst, size_t limit)
{
    std::vector<size_t> out;
    std::unordered_set<size_t> seen;
    auto add = [&](size_t i) {
        if (out.size() < limit && seen.insert(i).second)
        {
            out.push_back(i);
        }
    };
    const auto first = std::min(maxFirst, nameMatches.size());
    for (size_t i = 0; i < first; i++)
    {
        add(nameMatches[i]);
    }
    for (const auto i : found)
    {
        add(i);
    }
    for (size_t i = first; i < nameMatches.size(); i++)
    {
        add(nameMatches[i]);
    }
    return out;
}

Caption parseCaption(const QString &reply)
{
    static const QRegularExpression lineRegex(
        uR"(^\W*(WHAT|POSE|FACE|MOVE|TEXT|MOOD|SEARCH)\W*:\W*(.*)$)"_s);

    Caption caption;
    for (const auto &line : reply.split('\n', Qt::SkipEmptyParts))
    {
        const auto match = lineRegex.match(line.trimmed());
        if (!match.hasMatch())
        {
            continue;
        }
        const auto field = match.captured(1);
        const auto value = match.captured(2).trimmed();
        if (field == u"WHAT")
        {
            caption.what = value;
        }
        else if (field == u"POSE")
        {
            caption.pose = value;
        }
        else if (field == u"FACE")
        {
            caption.face = value;
        }
        else if (field == u"MOVE")
        {
            caption.move = value;
        }
        else if (field == u"TEXT")
        {
            auto bare = value.toLower();
            bare.remove('.');
            bare = bare.trimmed();
            if (bare != u"none" && bare != u"no text")
            {
                caption.text = value;
            }
        }
        else if (field == u"MOOD")
        {
            caption.mood = value;
        }
        else
        {
            caption.search.clear();
            for (const auto &phrase : value.split('|'))
            {
                auto trimmed = phrase.trimmed();
                if (!trimmed.isEmpty() && caption.search.size() < 8)
                {
                    caption.search.append(trimmed);
                }
            }
        }
    }
    return caption;
}

QStringList pieces(const QString &name, const Caption &caption)
{
    QStringList out{
        QStringList{name, caption.what, caption.pose, caption.face,
                    caption.text, caption.mood}
            .join(u". "_s),
    };
    auto add = [&out](const QString &text) {
        if (!text.isEmpty())
        {
            out.append(text);
        }
    };
    add(caption.what);
    add(caption.pose);
    if (!caption.text.isEmpty())
    {
        add(u"text that says "_s + caption.text);
    }
    for (const auto &phrase : caption.search)
    {
        add(phrase);
    }
    return out;
}

std::optional<Picture> renderPicture(const QByteArray &data)
{
    QBuffer buffer;
    buffer.setData(data);
    if (!buffer.open(QIODevice::ReadOnly))
    {
        return std::nullopt;
    }
    QImageReader reader(&buffer);
    const auto count = reader.supportsAnimation() ? reader.imageCount() : 1;

    if (count <= 1)
    {
        const auto image = reader.read();
        if (image.isNull())
        {
            return std::nullopt;
        }
        return Picture{.image = fitted(image, STILL_SIZE), .animated = false};
    }

    std::array<QImage, SHEET_FRAMES> frames;
    QImage last;
    int next = 0;
    for (int i = 0; i < count && next < SHEET_FRAMES; i++)
    {
        auto image = reader.read();
        if (image.isNull())
        {
            break;
        }
        last = std::move(image);
        while (next < SHEET_FRAMES && next * count / SHEET_FRAMES == i)
        {
            frames[next] = fitted(last, FRAME_SIZE);
            next++;
        }
    }
    if (last.isNull())
    {
        return std::nullopt;
    }
    // A broken animation keeps showing its last good frame
    for (; next < SHEET_FRAMES; next++)
    {
        frames[next] = fitted(last, FRAME_SIZE);
    }

    QImage sheet(FRAME_SIZE * 2, FRAME_SIZE * 2, QImage::Format_RGB32);
    QPainter painter(&sheet);
    for (int i = 0; i < SHEET_FRAMES; i++)
    {
        painter.drawImage((i % 2) * FRAME_SIZE, (i / 2) * FRAME_SIZE,
                          frames[i]);
    }
    painter.end();
    return Picture{.image = sheet, .animated = true};
}

QString toDataUrl(const QImage &image)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "JPEG", 90))
    {
        return {};
    }
    return u"data:image/jpeg;base64,"_s + QString::fromLatin1(bytes.toBase64());
}

QJsonObject captionRequest(const QString &model, const QString &name,
                           const Picture &picture)
{
    return {
        {"model", model},
        {"max_tokens", 600},
        {"reasoning", QJsonObject{{"enabled", false}}},
        {"messages",
         QJsonArray{
             QJsonObject{{"role", "system"}, {"content", CAPTION_SYSTEM}},
             QJsonObject{
                 {"role", "user"},
                 {"content",
                  QJsonArray{
                      QJsonObject{
                          {"type", "image_url"},
                          {"image_url",
                           QJsonObject{{"url", toDataUrl(picture.image)}}},
                      },
                      QJsonObject{
                          {"type", "text"},
                          {"text", captionPrompt(name, picture.animated)},
                      },
                  }},
             },
         }},
    };
}

QString parseCompletion(const QJsonObject &reply)
{
    return reply["choices"][0]["message"]["content"].toString().trimmed();
}

QJsonObject embedRequest(const QString &model, const QStringList &texts,
                         bool isQuery)
{
    // The model needs these prefixes, without them matches are near random
    const auto prefix = isQuery ? u"query: "_s : u"passage: "_s;
    QJsonArray input;
    for (const auto &text : texts)
    {
        input.append(prefix + text);
    }
    return {
        {"model", model},
        {"input", input},
        {"encoding_format", "base64"},
    };
}

std::vector<std::vector<float>> parseEmbeddings(const QJsonObject &reply,
                                                qsizetype count)
{
    const auto data = reply["data"].toArray();
    if (count <= 0 || data.size() != count)
    {
        return {};
    }

    std::vector<std::vector<float>> out(static_cast<size_t>(count));
    for (qsizetype i = 0; i < count; i++)
    {
        const auto item = data[i].toObject();
        const auto index = item["index"].toInteger(i);
        if (index < 0 || index >= count)
        {
            return {};
        }
        auto &values = out[static_cast<size_t>(index)];
        const auto embedding = item["embedding"];
        if (embedding.isString())
        {
            const auto bytes =
                QByteArray::fromBase64(embedding.toString().toLatin1());
            if (bytes.size() < qsizetype(DIMENSIONS * sizeof(float)))
            {
                return {};
            }
            values.resize(DIMENSIONS);
            std::memcpy(values.data(), bytes.constData(),
                        DIMENSIONS * sizeof(float));
        }
        else
        {
            const auto list = embedding.toArray();
            if (list.size() < DIMENSIONS)
            {
                return {};
            }
            values.reserve(DIMENSIONS);
            for (int d = 0; d < DIMENSIONS; d++)
            {
                values.push_back(float(list[d].toDouble()));
            }
        }
        normalize(values);
    }

    if (std::ranges::any_of(out, [](const auto &v) {
            return v.empty();
        }))
    {
        return {};
    }
    return out;
}

Vector pack(std::span<const float> values)
{
    float max = 0;
    for (const auto v : values)
    {
        max = std::max(max, std::abs(v));
    }

    Vector out{.values = QByteArray(qsizetype(values.size()), '\0')};
    if (max <= 0)
    {
        return out;
    }
    auto *bytes = reinterpret_cast<qint8 *>(out.values.data());
    double sum = 0;
    for (size_t i = 0; i < values.size(); i++)
    {
        const auto rounded = std::lround(values[i] / max * 127.F);
        bytes[i] = qint8(rounded);
        sum += double(rounded * rounded);
    }
    out.scale = float(1.0 / std::sqrt(sum));
    return out;
}

float similarity(const Vector &a, std::span<const float> b)
{
    if (size_t(a.values.size()) != b.size())
    {
        return 0;
    }
    const auto *bytes = reinterpret_cast<const qint8 *>(a.values.constData());
    // Four sums, so the compiler can use SIMD without -ffast-math
    std::array<float, 4> sums{};
    const auto size = b.size();
    size_t i = 0;
    for (; i + 4 <= size; i += 4)
    {
        for (size_t lane = 0; lane < 4; lane++)
        {
            sums[lane] += float(bytes[i + lane]) * b[i + lane];
        }
    }
    float sum = sums[0] + sums[1] + sums[2] + sums[3];
    for (; i < size; i++)
    {
        sum += float(bytes[i]) * b[i];
    }
    return sum * a.scale;
}

std::vector<size_t> rank(const std::vector<EntryPtr> &entries,
                         std::span<const float> query)
{
    std::vector<std::pair<float, size_t>> scored;
    scored.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); i++)
    {
        const auto &vectors = entries[i]->vectors;
        if (vectors.empty())
        {
            continue;
        }
        // The whole description says what fits overall, the best single piece
        // catches one detail that was remembered
        float best = -1;
        for (size_t v = 1; v < vectors.size(); v++)
        {
            best = std::max(best, similarity(vectors[v], query));
        }
        scored.emplace_back(similarity(vectors[0], query) + best, i);
    }
    std::ranges::stable_sort(scored, [](const auto &a, const auto &b) {
        return a.first > b.first;
    });

    std::vector<size_t> out;
    out.reserve(scored.size());
    for (const auto &[score, i] : scored)
    {
        out.push_back(i);
    }
    return out;
}

QJsonObject decisionRequest(const QString &model, const QString &query,
                            const std::vector<EntryPtr> &shortlist)
{
    QJsonObject criteria;
    for (size_t i = 0; i < shortlist.size(); i++)
    {
        criteria.insert(u"e"_s + QString::number(i),
                        decisionText(parseCaption(shortlist[i]->caption)));
    }
    return {
        {"model", model},
        {"state", u"A chatter forgot the name of an emote and describes what "
                  "they remember seeing: \""_s +
                      query + u"\""_s},
        {"questions",
         QJsonObject{
             {"pick",
              QJsonObject{
                  {"type", "choice"},
                  {"instructions",
                   "Which emote is the one they are describing? What they say "
                   "they saw (pose, hands, action, character, text) must "
                   "match the emote."},
                  {"criteria", criteria},
              }},
         }},
    };
}

std::vector<size_t> parseDecision(const QJsonObject &reply, size_t count)
{
    const auto probabilities =
        reply["answers"]["pick"]["probabilities"].toObject();
    if (probabilities.isEmpty())
    {
        return {};
    }

    std::vector<std::pair<qint64, size_t>> scored;
    scored.reserve(count);
    for (size_t i = 0; i < count; i++)
    {
        // Tiny differences are noise, the order from before is better there
        const auto p = probabilities[u"e"_s + QString::number(i)].toDouble();
        scored.emplace_back(std::llround(p * 10000), i);
    }
    std::ranges::stable_sort(scored, [](const auto &a, const auto &b) {
        return a.first > b.first;
    });

    std::vector<size_t> out;
    out.reserve(count);
    for (const auto &[p, i] : scored)
    {
        out.push_back(i);
    }
    return out;
}

FailureInfo classifyFailure(std::optional<int> status, const QByteArray &body,
                            const QString &networkError)
{
    if (!status)
    {
        return {
            .kind = Failure::Temporary,
            .message = u"OpenRouter can't be reached ("_s + networkError + u")",
        };
    }

    const auto reply = QJsonDocument::fromJson(body).object();
    const auto error = reply.value("error")["message"].toString();
    const auto detail =
        error.isEmpty() ? u"HTTP "_s + QString::number(*status) : error;

    switch (*status)
    {
        case 401:
            return {
                .kind = Failure::Account,
                .message = u"OpenRouter doesn't accept the API key"_s,
            };
        case 402:
            return {
                .kind = Failure::Account,
                .message = u"OpenRouter needs more credits"_s,
            };
        case 403:
            // Also used for a single input that was flagged
            if (error.contains(u"limit"_s, Qt::CaseInsensitive))
            {
                return {
                    .kind = Failure::Account,
                    .message = u"The spending limit of the OpenRouter key is "
                               "used up"_s,
                };
            }
            return {
                .kind = Failure::Request,
                .message = u"OpenRouter: "_s + detail,
            };
        case 408:
        case 429:
            return {
                .kind = Failure::Temporary,
                .message = u"OpenRouter is busy"_s,
            };
        default:
            return {
                .kind = *status >= 500 ? Failure::Temporary : Failure::Request,
                .message = u"OpenRouter: "_s + detail,
            };
    }
}

void writeHeader(QIODevice &device)
{
    QDataStream stream(&device);
    stream << INDEX_MAGIC << INDEX_VERSION;
}

void writeEntry(QIODevice &device, const Entry &entry)
{
    QByteArray record;
    {
        QDataStream stream(&record, QIODevice::WriteOnly);
        stream.setVersion(QDataStream::Qt_6_0);
        stream << entry.key << entry.name << entry.caption
               << quint32(entry.vectors.size());
        for (const auto &vector : entry.vectors)
        {
            stream << vector.scale << vector.values;
        }
    }
    QByteArray framed;
    {
        QDataStream stream(&framed, QIODevice::WriteOnly);
        stream << record << qChecksum(record);
    }
    device.write(framed);
}

IndexFile readIndex(QIODevice &device)
{
    IndexFile out;

    QDataStream stream(&device);
    quint32 magic = 0;
    quint32 version = 0;
    stream >> magic >> version;
    if (stream.status() != QDataStream::Ok || magic != INDEX_MAGIC ||
        version != INDEX_VERSION)
    {
        return out;
    }
    out.validSize = device.pos();

    while (!device.atEnd())
    {
        // Check the length first, a damaged one could ask for gigabytes
        const auto peeked = device.peek(4);
        if (peeked.size() < 4)
        {
            break;
        }
        quint32 size = 0;
        QDataStream(peeked) >> size;
        if (size > MAX_RECORD_SIZE)
        {
            break;
        }

        QByteArray record;
        quint16 checksum = 0;
        stream >> record >> checksum;
        if (stream.status() != QDataStream::Ok || checksum != qChecksum(record))
        {
            break;
        }

        Entry entry;
        quint32 count = 0;
        QDataStream fields(record);
        fields.setVersion(QDataStream::Qt_6_0);
        fields >> entry.key >> entry.name >> entry.caption >> count;
        for (quint32 i = 0; i < count && fields.status() == QDataStream::Ok;
             i++)
        {
            Vector vector;
            fields >> vector.scale >> vector.values;
            entry.vectors.push_back(std::move(vector));
        }
        if (fields.status() != QDataStream::Ok)
        {
            break;
        }
        out.entries.push_back(std::move(entry));
        out.validSize = device.pos();
    }
    return out;
}

}  // namespace chatterino::emotesearch
