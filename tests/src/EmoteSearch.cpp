// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/emotesearch/EmoteSearchImpl.hpp"
#include "Test.hpp"

#include <QBuffer>
#include <QJsonArray>
#include <QJsonDocument>

#include <cmath>

using namespace chatterino;
using namespace chatterino::emotesearch;
using namespace Qt::StringLiterals;

namespace {

const QString REPLY = uR"(WHAT: a yellow blushing emoji
**POSE:** two index fingers touching each other
FACE: looking away, blush
- MOVE: the fingers tap
TEXT: None.
MOOD: shy
SEARCH: fingers touching | shy emoji |  | blushing face)"_s;

/// 8x4 pixels, 8 frames: 2x red, 2x green, 2x blue, 2x yellow
const QByteArray ANIMATION = QByteArray::fromBase64(
    "R0lGODlhCAAEAIEAAP8AAAAAAAAAAAAAACH/C05FVFNDQVBFMi4wAwEAAAAh+QQABQ"
    "AAACwAAAAACAAEAAAIDQADABhIsKDBgwgJBgQAIfkEAQUAAgAsAAAAAAIAAQCB/wAA"
    "AAAAAAAAAAAACAUAAQQICAAh+QQBBQACACwAAAAACAAEAIEA/wAAAAAAAAAAAAAIDg"
    "ABAAggsKDBgwgTCgwIACH5BAEFAAIALAIAAAACAAEAgQD/AAAAAAAAAAAAAAgFAAEE"
    "CAgAIfkEAQUAAgAsAAAAAAgABACBAAD/AAAAAAAAAAAACA4AAQgEEGCgwYMIEwoMCA"
    "Ah+QQBBQACACwEAAAAAgABAIEAAP8AAAAAAAAAAAAIBQABBAgIACH5BAEFAAIALAAA"
    "AAAIAAQAgf//AAAAAAAAAAAAAAgNAAEIHBhgoMGDCBMGBAAh+QQBBQACACwGAAAAAg"
    "ABAIH//wAAAAAAAAAAAAAIBQABBAgIADs=");

/// Points along one dimension
std::vector<float> axis(int dimension)
{
    std::vector<float> out(DIMENSIONS, 0.F);
    out[size_t(dimension)] = 1;
    return out;
}

EntryPtr entry(const QString &key, const std::vector<std::vector<float>> &v)
{
    Entry out{.key = key, .name = key, .caption = REPLY, .vectors = {}};
    for (const auto &values : v)
    {
        out.vectors.push_back(pack(values));
    }
    return std::make_shared<const Entry>(std::move(out));
}

QByteArray png(const QImage &image)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

}  // namespace

TEST(EmoteSearch, ParseCaption)
{
    const auto caption = parseCaption(REPLY);
    EXPECT_TRUE(caption.isValid());
    EXPECT_EQ(caption.what, "a yellow blushing emoji");
    EXPECT_EQ(caption.pose, "two index fingers touching each other");
    EXPECT_EQ(caption.move, "the fingers tap");
    EXPECT_EQ(caption.text, "");
    EXPECT_EQ(caption.mood, "shy");
    EXPECT_EQ(caption.search,
              (QStringList{"fingers touching", "shy emoji", "blushing face"}));

    EXPECT_EQ(parseCaption("TEXT: NO WAY").text, "NO WAY");
    EXPECT_FALSE(parseCaption("I can't help with that").isValid());
    EXPECT_FALSE(parseCaption("WHAT: a cat").isValid());
    EXPECT_FALSE(parseCaption("").isValid());
    // At most 8 phrases
    EXPECT_EQ(parseCaption("SEARCH: 1|2|3|4|5|6|7|8|9|10").search.size(), 8);
}

TEST(EmoteSearch, Pieces)
{
    auto caption = parseCaption(REPLY);
    EXPECT_EQ(pieces("Shyy", caption),
              (QStringList{
                  "Shyy. a yellow blushing emoji. two index fingers touching "
                  "each other. looking away, blush. . shy",
                  "a yellow blushing emoji",
                  "two index fingers touching each other",
                  "fingers touching",
                  "shy emoji",
                  "blushing face",
              }));
    caption.text = "HI";
    EXPECT_TRUE(pieces("Shyy", caption).contains("text that says HI"));
}

TEST(EmoteSearch, ChooseBackend)
{
    BackendState state{
        .mode = EmbedMode::Auto,
        .localUsable = true,
        .localLoaded = false,
        .freeVramMb = 9000,
        .minFreeVramMb = 4096,
        .hasKey = true,
    };
    EXPECT_EQ(chooseBackend(state), EmbedBackend::Local);

    // Another model uses 15 of 16 GB
    state.freeVramMb = 1000;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::OpenRouter);
    state.freeVramMb = 4095;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::OpenRouter);
    state.hasKey = false;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::None);
    state.hasKey = true;

    // Loaded already, so what it uses isn't free anymore
    state.localLoaded = true;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::Local);
    EXPECT_FALSE(shouldUnload(state));
    state.freeVramMb = 1023;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::OpenRouter);
    EXPECT_TRUE(shouldUnload(state));

    // Not an NVIDIA card
    state.freeVramMb = std::nullopt;
    state.localLoaded = false;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::OpenRouter);

    state.freeVramMb = 9000;
    state.localUsable = false;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::OpenRouter);

    state.mode = EmbedMode::Local;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::None);
    state.localUsable = true;
    state.freeVramMb = 10;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::Local);
    state.localLoaded = true;
    EXPECT_FALSE(shouldUnload(state));

    state.mode = EmbedMode::OpenRouter;
    state.freeVramMb = 9000;
    EXPECT_EQ(chooseBackend(state), EmbedBackend::OpenRouter);
    EXPECT_TRUE(shouldUnload(state));
    state.localLoaded = false;
    EXPECT_FALSE(shouldUnload(state));
}

TEST(EmoteSearch, Names)
{
    EXPECT_EQ(nameMatch("SqShy", "shy"), 1);
    EXPECT_EQ(nameMatch("Shyy", "shy"), 2);
    EXPECT_EQ(nameMatch("shy", "SHY"), 3);
    EXPECT_EQ(nameMatch("peepoShy", "peepo shy"), 3);
    EXPECT_EQ(nameMatch("peepoHappy", "shy"), 0);
    EXPECT_EQ(nameMatch("shy", "s"), 0);
    EXPECT_EQ(nameMatch("shy", ""), 0);

    const QStringList names{"peepoShy", "Kappa", "Shyy", "SqShy"};
    EXPECT_EQ(matchNames(names, "shy"), (std::vector<size_t>{2, 3, 0}));

    EXPECT_EQ(mergeNameMatches({2, 3, 0}, {1, 3, 4}, 2, 10),
              (std::vector<size_t>{2, 3, 1, 4, 0}));
    EXPECT_EQ(mergeNameMatches({2, 3, 0}, {1, 3, 4}, 2, 3),
              (std::vector<size_t>{2, 3, 1}));
    EXPECT_EQ(mergeNameMatches({}, {1, 0}, 8, 10), (std::vector<size_t>{1, 0}));
}

TEST(EmoteSearch, RenderPicture)
{
    QImage still(10, 20, QImage::Format_ARGB32);
    still.fill(Qt::transparent);
    auto picture = renderPicture(png(still));
    ASSERT_TRUE(picture.has_value());
    EXPECT_FALSE(picture->animated);
    EXPECT_EQ(picture->image.size(), QSize(448, 448));
    EXPECT_EQ(picture->image.pixelColor(224, 224), QColor(128, 128, 128));

    picture = renderPicture(ANIMATION);
    ASSERT_TRUE(picture.has_value());
    EXPECT_TRUE(picture->animated);
    EXPECT_EQ(picture->image.size(), QSize(784, 784));
    // The four frames in reading order
    EXPECT_EQ(picture->image.pixelColor(196, 230), QColor(255, 0, 0));
    EXPECT_EQ(picture->image.pixelColor(588, 230), QColor(0, 255, 0));
    EXPECT_EQ(picture->image.pixelColor(196, 622), QColor(0, 0, 255));
    EXPECT_EQ(picture->image.pixelColor(588, 622), QColor(255, 255, 0));
    // Wide emotes keep their shape
    EXPECT_EQ(picture->image.pixelColor(196, 10), QColor(128, 128, 128));

    EXPECT_FALSE(renderPicture("not a picture").has_value());
    EXPECT_FALSE(renderPicture({}).has_value());

    EXPECT_TRUE(
        toDataUrl(picture->image).startsWith("data:image/jpeg;base64,"));
}

TEST(EmoteSearch, CaptionRequest)
{
    QImage image(4, 4, QImage::Format_RGB32);
    image.fill(Qt::red);
    // %1 must not be treated as a placeholder
    const auto request =
        captionRequest("model", "%1\"x", {.image = image, .animated = true});
    EXPECT_EQ(request["model"], "model");
    const auto content = request["messages"][1]["content"];
    EXPECT_TRUE(content[0]["image_url"]["url"].toString().startsWith("data:"));
    const auto text = content[1]["text"].toString();
    EXPECT_TRUE(text.startsWith("Emote name: \"%1\"x\" (can be slang"));
    EXPECT_TRUE(text.contains("4 frames"));
    EXPECT_FALSE(text.contains("still image"));

    const auto stillRequest =
        captionRequest("model", "x", {.image = image, .animated = false});
    const auto still =
        stillRequest["messages"][1]["content"][1]["text"].toString();
    EXPECT_FALSE(still.contains("4 frames"));
    EXPECT_TRUE(still.contains("still image"));

    EXPECT_EQ(
        parseCompletion(QJsonDocument::fromJson(
                            R"({"choices":[{"message":{"content":" hi\n"}}]})")
                            .object()),
        "hi");
    EXPECT_EQ(parseCompletion({{"error", "x"}}), "");
}

TEST(EmoteSearch, Embeddings)
{
    const auto request = embedRequest("m", {"a", "b"}, true);
    EXPECT_EQ(request["input"], (QJsonArray{"query: a", "query: b"}));
    EXPECT_EQ(embedRequest("m", {"a"}, false).value("input"),
              (QJsonArray{"passage: a"}));

    // As base64 with more dimensions than needed, out of order
    std::vector<float> longer(2048, 0.F);
    longer[1] = 3;
    longer[2000] = 100;
    const auto base64 = QString::fromLatin1(
        QByteArray(reinterpret_cast<const char *>(longer.data()),
                   qsizetype(longer.size() * sizeof(float)))
            .toBase64());
    QJsonArray list;
    for (int i = 0; i < 600; i++)
    {
        list.append(i == 0 ? 2.0 : 0.0);
    }
    const QJsonObject reply{
        {"data",
         QJsonArray{
             QJsonObject{{"index", 1}, {"embedding", base64}},
             QJsonObject{{"index", 0}, {"embedding", list}},
         }},
    };
    const auto vectors = parseEmbeddings(reply, 2);
    ASSERT_EQ(vectors.size(), 2);
    EXPECT_EQ(vectors[0], axis(0));
    EXPECT_EQ(vectors[1], axis(1));

    EXPECT_TRUE(parseEmbeddings(reply, 3).empty());
    EXPECT_TRUE(parseEmbeddings({}, 1).empty());
    EXPECT_TRUE(
        parseEmbeddings({{"data", QJsonArray{QJsonObject{
                                      {"index", 0}, {"embedding", "AAAA"}}}}},
                        1)
            .empty());
    // The same index twice leaves the other one empty
    EXPECT_TRUE(
        parseEmbeddings({{"data",
                          QJsonArray{
                              QJsonObject{{"index", 1}, {"embedding", base64}},
                              QJsonObject{{"index", 1}, {"embedding", base64}},
                          }}},
                        2)
            .empty());
}

TEST(EmoteSearch, PackKeepsSimilarity)
{
    std::vector<float> a(DIMENSIONS);
    std::vector<float> b(DIMENSIONS);
    double aa = 0;
    double bb = 0;
    for (int i = 0; i < DIMENSIONS; i++)
    {
        a[size_t(i)] = float(std::sin(i * 1.7));
        b[size_t(i)] = float(std::sin(i * 1.7) + std::cos(i * 0.3));
        aa += a[size_t(i)] * a[size_t(i)];
        bb += b[size_t(i)] * b[size_t(i)];
    }
    double exact = 0;
    for (size_t i = 0; i < a.size(); i++)
    {
        a[i] = float(a[i] / std::sqrt(aa));
        b[i] = float(b[i] / std::sqrt(bb));
        exact += a[i] * b[i];
    }
    EXPECT_NEAR(similarity(pack(a), a), 1.0, 0.001);
    EXPECT_NEAR(similarity(pack(a), b), exact, 0.003);
    EXPECT_EQ(similarity(pack(std::vector<float>(DIMENSIONS, 0.F)), a), 0);
    EXPECT_EQ(similarity({}, a), 0);
}

TEST(EmoteSearch, Rank)
{
    const auto query = axis(3);
    const std::vector<EntryPtr> entries{
        entry("nothing", {axis(0), axis(1)}),
        entry("not embedded", {}),
        entry("one piece", {axis(0), axis(1), axis(3)}),
        entry("everything", {axis(3), axis(3)}),
        entry("nothing either", {axis(0), axis(1)}),
    };
    EXPECT_EQ(rank(entries, query), (std::vector<size_t>{3, 2, 0, 4}));
    EXPECT_TRUE(rank({}, query).empty());
}

TEST(EmoteSearch, Decision)
{
    const std::vector<EntryPtr> entries{entry("a", {}), entry("b", {})};
    const auto request = decisionRequest("m", "two \"fingers\"", entries);
    const auto criteria = request["questions"]["pick"]["criteria"].toObject();
    EXPECT_EQ(criteria.size(), 2);
    EXPECT_TRUE(criteria["e1"].toString().contains("text: none"));
    EXPECT_TRUE(request["state"].toString().endsWith("\"two \"fingers\"\""));

    const auto reply = QJsonDocument::fromJson(
                           R"({"answers":{"pick":{"probabilities":
                {"e0":0.1,"e1":0.10001,"e2":0.7,"e3":0}}}})")
                           .object();
    // 0 and 1 are as good as equal, 4 is missing
    EXPECT_EQ(parseDecision(reply, 5), (std::vector<size_t>{2, 0, 1, 3, 4}));
    EXPECT_TRUE(parseDecision({}, 5).empty());
}

TEST(EmoteSearch, Failures)
{
    auto kind = [](std::optional<int> status, const QByteArray &body = {}) {
        return classifyFailure(status, body, "x").kind;
    };
    EXPECT_EQ(kind(std::nullopt), Failure::Temporary);
    EXPECT_EQ(kind(401), Failure::Account);
    EXPECT_EQ(kind(402), Failure::Account);
    EXPECT_EQ(kind(403, R"({"error":{"message":"Key limit exceeded"}})"),
              Failure::Account);
    EXPECT_EQ(kind(403, R"({"error":{"message":"Input was flagged"}})"),
              Failure::Request);
    EXPECT_EQ(kind(429), Failure::Temporary);
    EXPECT_EQ(kind(502), Failure::Temporary);
    EXPECT_EQ(kind(400), Failure::Request);
}

TEST(EmoteSearch, IndexFile)
{
    QByteArray bytes;
    qsizetype complete = 0;
    {
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        writeHeader(buffer);
        writeEntry(buffer, *entry("a", {}));
        writeEntry(buffer, *entry("a", {axis(1), axis(2)}));
        complete = bytes.size();
        writeEntry(buffer, *entry("b", {axis(3)}));
    }

    auto read = [](QByteArray data) {
        QBuffer buffer(&data);
        buffer.open(QIODevice::ReadOnly);
        return readIndex(buffer);
    };

    auto index = read(bytes);
    EXPECT_EQ(index.validSize, bytes.size());
    ASSERT_EQ(index.entries.size(), 3);
    EXPECT_EQ(index.entries[1].key, "a");
    EXPECT_EQ(index.entries[1].caption, REPLY);
    ASSERT_EQ(index.entries[1].vectors.size(), 2);
    EXPECT_NEAR(similarity(index.entries[1].vectors[1], axis(2)), 1, 0.001);

    // Cut off while writing the last one
    for (const auto missing : {1, 3, 100, 500})
    {
        index = read(bytes.chopped(missing));
        EXPECT_EQ(index.entries.size(), 2);
        EXPECT_EQ(index.validSize, complete);
    }

    // Damaged content and a damaged length
    auto damaged = bytes;
    damaged[complete + 50] = char(damaged[complete + 50] ^ 1);
    EXPECT_EQ(read(damaged).validSize, complete);
    damaged = bytes;
    damaged[complete] = '\x7F';
    EXPECT_EQ(read(damaged).validSize, complete);

    EXPECT_EQ(read("something else").validSize, 0);
    EXPECT_EQ(read({}).validSize, 0);
}
