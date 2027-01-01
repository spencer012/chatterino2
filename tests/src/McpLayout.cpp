// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/Channel.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/CommandController.hpp"
#include "controllers/hotkeys/HotkeyController.hpp"
#include "controllers/mcp/McpServer.hpp"
#include "controllers/plugins/PluginController.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/Channel.hpp"
#include "mocks/EmoteController.hpp"
#include "mocks/Logging.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "widgets/helper/NotebookTab.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/splits/ClosedSplits.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/splits/SplitContainer.hpp"
#include "widgets/splits/SplitInput.hpp"
#include "widgets/Window.hpp"

#include <QCoreApplication>
#include <QEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

using namespace chatterino;
using namespace Qt::Literals;

namespace {

class MockApplication : public mock::BaseApplication
{
public:
    MockApplication()
        : windowManager(this->args_, this->paths_, this->settings, this->theme,
                        this->fonts)
        , commands(this->paths_)
    {
    }

    HotkeyController *getHotkeys() override
    {
        return &this->hotkeys;
    }

    WindowManager *getWindows() override
    {
        return &this->windowManager;
    }

    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    CommandController *getCommands() override
    {
        return &this->commands;
    }

    EmoteController *getEmotes() override
    {
        return &this->emotes;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    BttvEmotes *getBttvEmotes() override
    {
        return &this->bttv;
    }

    FfzEmotes *getFfzEmotes() override
    {
        return &this->ffz;
    }

    SeventvEmotes *getSeventvEmotes() override
    {
        return &this->seventv;
    }

    ILogging *getChatLogger() override
    {
        return &this->logging;
    }

#ifdef CHATTERINO_HAVE_PLUGINS
    PluginController *getPlugins() override
    {
        return &this->plugins;
    }

    PluginController plugins{this->paths_};
#endif

    mock::MockTwitchIrcServer twitch;
    BttvEmotes bttv;
    FfzEmotes ffz;
    SeventvEmotes seventv;
    mock::EmptyLogging logging;
    HotkeyController hotkeys;
    WindowManager windowManager;
    AccountController accounts;
    CommandController commands;
    mock::EmoteController emotes;
};

class McpLayoutTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        this->app = std::make_unique<MockApplication>();
        // Settings are shared by all tests of this process
        this->app->settings.mcpServerAllowChanges = true;
        this->app->settings.lockNotebookLayout = false;
        this->server = std::make_unique<mcp::McpServer>(this->app->settings);
        this->window = &this->app->windowManager.createWindow(WindowType::Popup,
                                                              {.show = false});
        this->window->resize(1000, 600);
    }

    void TearDown() override
    {
        while (!ClosedSplits::empty())
        {
            ClosedSplits::pop();
        }
        this->server.reset();
        delete this->window;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        this->app.reset();
    }

    SplitContainer *addTab(const QStringList &channels)
    {
        auto *page = this->window->getNotebook().addPage(false);
        for (const auto &name : channels)
        {
            auto *split = new Split(page);
            split->setChannel(
                IndirectChannel{std::make_shared<mock::MockChannel>(name)});
            page->insertSplit(split);
        }
        return page;
    }

    QJsonObject callTool(const QString &name, const QJsonObject &arguments)
    {
        QJsonObject out;
        this->server->handleMessage(
            {
                {"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params",
                 QJsonObject{{"name", name}, {"arguments", arguments}}},
            },
            [&](const std::optional<QJsonObject> &response) {
                auto result = response->value("result").toObject();
                auto text = result.value("content")
                                .toArray()
                                .at(0)
                                .toObject()
                                .value("text")
                                .toString();
                if (result.value("isError").toBool())
                {
                    out = {{"error", text}};
                    return;
                }
                out = QJsonDocument::fromJson(text.toUtf8()).object();
            });
        return out;
    }

    QJsonArray listTabs(const QString &contains = {})
    {
        return this->callTool("list_tabs", {{"contains", contains}})
            .value("windows")
            .toArray()
            .at(0)
            .toObject()
            .value("tabs")
            .toArray();
    }

    QJsonObject tab(int index)
    {
        return this->listTabs().at(index).toObject();
    }

    QString tabId(int index)
    {
        return this->tab(index).value("id").toString();
    }

    QString splitId(int tabIndex, int index)
    {
        return this->tab(tabIndex)
            .value("splits")
            .toArray()
            .at(index)
            .toObject()
            .value("id")
            .toString();
    }

    QStringList titles()
    {
        QStringList out;
        for (const auto &tab : this->listTabs())
        {
            out.append(tab.toObject().value("title").toString());
        }
        return out;
    }

    std::unique_ptr<MockApplication> app;
    std::unique_ptr<mcp::McpServer> server;
    Window *window = nullptr;
};

QString errorOf(const QJsonObject &result)
{
    return result.value("error").toString();
}

}  // namespace

TEST_F(McpLayoutTest, RenameTabs)
{
    this->addTab({"forsen", "/mentions"});
    this->addTab({"nymn"});
    this->addTab({"pajlada", "/mentions"});
    EXPECT_EQ(this->titles(),
              QStringList({"forsen, /mentions", "nymn", "pajlada, /mentions"}));

    auto matching = this->listTabs("/MENTIONS");
    ASSERT_EQ(matching.size(), 2);
    EXPECT_EQ(matching.at(1).toObject().value("index").toInt(), 2);

    auto result = this->callTool(
        "update_tabs",
        {{"tabs", QJsonArray{
                      QJsonObject{{"id", this->tabId(0)}, {"title", "forsen"}},
                      QJsonObject{{"id", this->tabId(2)},
                                  {"title", " Paj "},
                                  {"highlightsEnabled", false},
                                  {"alwaysShow", true}},
                  }}});
    EXPECT_EQ(errorOf(result), "");
    EXPECT_EQ(this->titles(), QStringList({"forsen", "nymn", "Paj"}));
    auto changed = this->tab(2);
    EXPECT_EQ(changed.value("automaticTitle"), "pajlada, /mentions");
    EXPECT_EQ(changed.value("highlightsEnabled"), false);
    EXPECT_EQ(changed.value("alwaysShow"), true);

    // "previous" undoes it
    result = this->callTool("update_tabs",
                            {{"tabs", result.value("previous").toArray()}});
    EXPECT_EQ(errorOf(result), "");
    EXPECT_EQ(this->titles(),
              QStringList({"forsen, /mentions", "nymn", "pajlada, /mentions"}));
    EXPECT_FALSE(this->tab(0).contains("automaticTitle"));
    EXPECT_FALSE(this->tab(2).contains("highlightsEnabled"));
    EXPECT_FALSE(this->tab(2).contains("alwaysShow"));
}

TEST_F(McpLayoutTest, RenameTabsIsAllOrNothing)
{
    this->addTab({"forsen"});
    QJsonObject valid{{"id", this->tabId(0)}, {"title", "x"}};

    for (const auto &bad : {
             QJsonObject{{"id", "t999999"}, {"title", "y"}},
             QJsonObject{{"id", this->tabId(0)}, {"title", "y"}},
         })
    {
        auto result =
            this->callTool("update_tabs", {{"tabs", QJsonArray{valid, bad}}});
        EXPECT_NE(errorOf(result), "");
    }
    for (const auto &bad : {
             QJsonObject{{"id", this->tabId(0)}},
             QJsonObject{{"id", this->tabId(0)}, {"name", "y"}},
             QJsonObject{{"id", this->tabId(0)}, {"title", 1}},
         })
    {
        auto result =
            this->callTool("update_tabs", {{"tabs", QJsonArray{bad}}});
        EXPECT_NE(errorOf(result), "");
    }
    EXPECT_NE(errorOf(this->callTool("update_tabs", {})), "");
    EXPECT_EQ(this->titles(), QStringList({"forsen"}));

    this->app->settings.mcpServerAllowChanges = false;
    auto result = this->callTool("update_tabs", {{"tabs", QJsonArray{valid}}});
    EXPECT_TRUE(errorOf(result).contains("turned off"));
    EXPECT_EQ(this->titles(), QStringList({"forsen"}));
}

TEST_F(McpLayoutTest, MoveTabs)
{
    for (const auto *name : {"a", "b", "c", "d", "e"})
    {
        this->addTab({name});
    }
    auto a = this->tabId(0);
    auto b = this->tabId(1);
    auto d = this->tabId(3);
    auto e = this->tabId(4);

    auto result = this->callTool("move_tabs",
                                 {{"tabs", QJsonArray{e, b}}, {"position", 0}});
    EXPECT_EQ(errorOf(result), "");
    EXPECT_EQ(this->titles(), QStringList({"e", "b", "a", "c", "d"}));
    auto original = result.value("previousOrder").toArray();

    this->callTool("move_tabs", {{"tabs", QJsonArray{e}}, {"position", -1}});
    EXPECT_EQ(this->titles(), QStringList({"b", "a", "c", "d", "e"}));

    this->callTool("move_tabs", {{"tabs", QJsonArray{b, a}}, {"after", d}});
    EXPECT_EQ(this->titles(), QStringList({"c", "d", "b", "a", "e"}));

    this->callTool("move_tabs", {{"tabs", QJsonArray{e}}, {"before", d}});
    EXPECT_EQ(this->titles(), QStringList({"c", "e", "d", "b", "a"}));

    for (const auto &bad : {
             QJsonObject{{"tabs", QJsonArray{a}}},
             QJsonObject{{"tabs", QJsonArray{a}}, {"position", 5}},
             QJsonObject{{"tabs", QJsonArray{a}}, {"position", -2}},
             QJsonObject{{"tabs", QJsonArray{a}}, {"before", a}},
             QJsonObject{{"tabs", QJsonArray{a}}, {"before", "t999999"}},
             QJsonObject{
                 {"tabs", QJsonArray{a}}, {"before", b}, {"position", 0}},
             QJsonObject{{"tabs", QJsonArray{a, a}}, {"position", 0}},
             QJsonObject{{"tabs", QJsonArray{}}, {"position", 0}},
         })
    {
        EXPECT_NE(errorOf(this->callTool("move_tabs", bad)), "");
    }
    EXPECT_EQ(this->titles(), QStringList({"c", "e", "d", "b", "a"}));

    this->callTool("move_tabs", {{"tabs", original}, {"position", 0}});
    EXPECT_EQ(this->titles(), QStringList({"a", "b", "c", "d", "e"}));
}

TEST_F(McpLayoutTest, MoveTabsRespectsLock)
{
    this->addTab({"a"});
    this->addTab({"b"});
    Notebook &notebook = this->window->getNotebook();
    notebook.setLockNotebookLayout(true);
    auto result = this->callTool(
        "move_tabs", {{"tabs", QJsonArray{this->tabId(1)}}, {"position", 0}});
    EXPECT_TRUE(errorOf(result).contains("locked"));
    EXPECT_EQ(this->titles(), QStringList({"a", "b"}));
}

TEST_F(McpLayoutTest, ArrangeSplits)
{
    auto *page = this->addTab({"a", "b", "c"});
    auto *other = this->addTab({"d", "e"});
    // Widgets are only laid out while they're visible
    this->window->setAttribute(Qt::WA_DontShowOnScreen);
    this->window->show();
    QCoreApplication::processEvents();
    auto before = page->getSplits();
    before.front()->getInput().setInputText("typed");
    auto *moved = other->getSplits().front();

    auto a = this->splitId(0, 0);
    auto b = this->splitId(0, 1);
    auto c = this->splitId(0, 2);
    auto d = this->splitId(1, 0);
    auto e = this->splitId(1, 1);
    auto originalLayout = this->tab(0).value("layout");
    EXPECT_EQ(originalLayout, (QJsonObject{{"direction", "row"},
                                           {"items", QJsonArray{a, b, c}}}));

    // c on the left, twice as wide as a above d above b
    auto layout = QJsonObject{
        {"direction", "row"},
        {"items",
         QJsonArray{
             QJsonObject{{"split", c}, {"size", 2}},
             QJsonObject{{"direction", "column"},
                         {"items", QJsonArray{a, d, b}}},
         }},
    };
    auto result = this->callTool("set_tab_layout",
                                 {{"tab", this->tabId(0)}, {"layout", layout}});
    ASSERT_EQ(errorOf(result), "");

    // The same splits, in the new order
    EXPECT_EQ(page->getSplits(),
              (std::vector<Split *>{before[2], before[0], moved, before[1]}));
    EXPECT_EQ(other->getSplits().size(), 1);
    EXPECT_EQ(moved->parentWidget(), page);
    EXPECT_EQ(before[0]->getInput().getInputText(), "typed");
    EXPECT_EQ(this->titles(), QStringList({"c, a, d, b", "e"}));

    ASSERT_GT(page->width(), 500);
    EXPECT_NEAR(before[2]->width(), page->width() * 2 / 3, 5);
    EXPECT_NEAR(before[0]->width(), page->width() / 3, 5);
    EXPECT_NEAR(before[0]->height(), page->height() / 3, 5);
    EXPECT_GT(moved->y(), before[0]->y());
    EXPECT_GT(before[1]->y(), moved->y());

    // The listed layout sets the same layout again
    auto listed = this->tab(0).value("layout");
    this->callTool("set_tab_layout",
                   {{"tab", this->tabId(0)}, {"layout", listed}});
    EXPECT_EQ(this->tab(0).value("layout"), listed);
    EXPECT_NEAR(before[2]->width(), page->width() * 2 / 3, 5);

    // Undo
    for (const auto &entry : result.value("previous").toArray())
    {
        EXPECT_EQ(errorOf(this->callTool("set_tab_layout", entry.toObject())),
                  "");
    }
    EXPECT_EQ(this->tab(0).value("layout"), originalLayout);
    EXPECT_EQ(this->titles(), QStringList({"a, b, c", "d, e"}));
    EXPECT_EQ(moved->parentWidget(), other);

    // A tab can be reduced to a plain split and built up again
    EXPECT_EQ(
        errorOf(this->callTool(
            "set_tab_layout",
            {{"tab", this->tabId(0)},
             {"layout", QJsonObject{{"direction", "column"},
                                    {"items", QJsonArray{e, a, b, c, d}}}}})),
        "");
    EXPECT_TRUE(other->getSplits().empty());
    EXPECT_EQ(errorOf(this->callTool("set_tab_layout",
                                     {{"tab", this->tabId(1)}, {"layout", d}})),
              "");
    EXPECT_EQ(this->titles(), QStringList({"e, a, b, c", "d"}));
    // Splits can still be added and closed by hand
    other->appendNewSplit(false);
    EXPECT_EQ(other->getSplits().size(), 2);
    page->deleteSplit(before[1]);
    EXPECT_EQ(this->titles().front(), "e, a, c");
}

TEST_F(McpLayoutTest, InvalidLayouts)
{
    this->addTab({"a", "b"});
    auto a = this->splitId(0, 0);
    auto b = this->splitId(0, 1);
    auto before = this->tab(0);

    auto row = [](const QJsonArray &items) {
        return QJsonObject{{"direction", "row"}, {"items", items}};
    };
    for (const QJsonValue &bad : std::initializer_list<QJsonValue>{
             QJsonValue(),
             a,
             row({a}),
             row({a, b, b}),
             row({a, b, "s999999"}),
             row({a, b, row({})}),
             row({a, b, 5}),
             row({a, QJsonObject{{"split", b}, {"size", 0}}}),
             row({a, QJsonObject{{"split", b}, {"size", "big"}}}),
             row({a, QJsonObject{{"split", b}, {"channel", "b"}}}),
             QJsonObject{{"direction", "left"}, {"items", QJsonArray{a, b}}},
             QJsonObject{{"items", QJsonArray{a, b}}},
         })
    {
        auto result = this->callTool(
            "set_tab_layout", {{"tab", this->tabId(0)}, {"layout", bad}});
        EXPECT_NE(errorOf(result), "");
        EXPECT_FALSE(errorOf(result).contains("turned off"));
    }
    EXPECT_EQ(this->tab(0), before);
}

TEST_F(McpLayoutTest, CloseSplits)
{
    this->addTab({"forsen", "/mentions"});
    this->addTab({"/mentions"});
    auto keep = this->splitId(0, 0);
    auto first = this->splitId(0, 1);
    auto second = this->splitId(1, 0);

    auto result = this->callTool("close_splits",
                                 {{"splits", QJsonArray{first, "s999999"}}});
    EXPECT_NE(errorOf(result), "");
    EXPECT_EQ(this->tab(0).value("splits").toArray().size(), 2);

    result =
        this->callTool("close_splits", {{"splits", QJsonArray{first, second}}});
    EXPECT_EQ(errorOf(result), "");
    EXPECT_EQ(result.value("closed").toArray().size(), 2);
    EXPECT_EQ(this->titles(), QStringList({"forsen", "empty"}));
    EXPECT_EQ(this->splitId(0, 0), keep);
    // Like splits closed by hand, they can be reopened
    EXPECT_EQ(ClosedSplits::size(), 2);
}
