// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/WindowDescriptors.hpp"
#include "Test.hpp"

#include <QJsonArray>
#include <QJsonObject>

using namespace chatterino;

TEST(SplitDescriptor, BannersHidden)
{
    // Layouts saved before the option existed show the banners.
    const QJsonObject old{
        {"type", "split"},
        {"data", QJsonObject{{"type", "twitch"}, {"name", "forsen"}}},
    };
    EXPECT_FALSE(SplitDescriptor::loadFromJSON(old).bannersHidden_);

    SplitDescriptor descriptor;
    descriptor.type_ = "twitch";
    descriptor.channelName_ = "forsen";
    descriptor.bannersHidden_ = true;
    const auto json = descriptor.toJson();
    EXPECT_TRUE(json.value("bannersHidden").toBool());

    const auto loaded = SplitDescriptor::loadFromJSON(json);
    EXPECT_TRUE(loaded.bannersHidden_);
    EXPECT_EQ(loaded.channelName_, "forsen");
}

TEST(SplitDescriptor, Stash)
{
    SplitDescriptor descriptor;
    descriptor.type_ = "twitch";
    descriptor.channelName_ = "forsen";
    // Nothing is added to the layout of splits without a stash
    EXPECT_FALSE(descriptor.toJson().contains("stash"));

    const auto time = QDateTime::fromMSecsSinceEpoch(1'700'000'000'123);
    descriptor.stash_ = {
        {.text = "newest \"quoted\" \u00e4", .stashedAt = time},
        {
            .text = "a reply",
            .stashedAt = time.addSecs(-60),
            .replyID = "abc-123",
            .replyUser = "pajlada",
        },
    };

    const auto loaded = SplitDescriptor::loadFromJSON(descriptor.toJson());
    ASSERT_EQ(loaded.stash_.size(), 2);
    EXPECT_EQ(loaded.stash_[0].text, descriptor.stash_[0].text);
    EXPECT_EQ(loaded.stash_[0].stashedAt, time);
    EXPECT_FALSE(loaded.stash_[0].isReply());
    EXPECT_EQ(loaded.stash_[1].text, "a reply");
    EXPECT_TRUE(loaded.stash_[1].isReply());
    EXPECT_EQ(loaded.stash_[1].replyID, "abc-123");
    EXPECT_EQ(loaded.stash_[1].replyUser, "pajlada");

    // Broken entries are skipped
    const QJsonObject broken{
        {"type", "split"},
        {"stash", QJsonArray{1, "a", QJsonObject{{"text", " "}}}},
    };
    EXPECT_TRUE(SplitDescriptor::loadFromJSON(broken).stash_.empty());
}
