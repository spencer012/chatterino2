// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "Application.hpp"
#include "common/Channel.hpp"
#include "controllers/filters/FilterRecord.hpp"
#include "controllers/mcp/McpTool.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "widgets/helper/NotebookTab.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/splits/SplitContainer.hpp"
#include "widgets/splits/SplitContainerNode.hpp"
#include "widgets/Window.hpp"

#include <QHash>
#include <QPointer>
#include <QSet>
#include <QVariant>

#include <algorithm>
#include <cmath>
#include <ranges>
#include <utility>

namespace chatterino::mcp {

using namespace Qt::StringLiterals;

namespace {

/// Layouts nested deeper than this are refused
constexpr int MAX_LAYOUT_DEPTH = 32;

/// Returns the id of a tab ("t1") or split ("s1"). It stays the same until
/// Chatterino is restarted, also when the tab or split is moved.
QString idOf(QObject *object, QChar prefix)
{
    static int lastId = 0;

    auto id = object->property("mcpId").toString();
    if (id.isEmpty())
    {
        id = prefix + QString::number(++lastId);
        object->setProperty("mcpId", id);
    }
    return id;
}

QString tabId(SplitContainer *page)
{
    return idOf(page, 't');
}

QString splitId(Split *split)
{
    return idOf(split, 's');
}

QString windowName(Window &window)
{
    if (window.getType() == WindowType::Main)
    {
        return u"main"_s;
    }
    return u"popup-%1"_s.arg(window.popupID().value_or(0));
}

/// The windows with tabs the user can arrange
std::vector<Window *> layoutWindows()
{
    std::vector<Window *> out;
    for (auto *window : getApp()->getWindows()->windows())
    {
        if (window->getType() != WindowType::Attached)
        {
            out.push_back(window);
        }
    }
    return out;
}

std::vector<SplitContainer *> pagesOf(Window &window)
{
    std::vector<SplitContainer *> out;
    auto &notebook = window.getNotebook();
    for (int i = 0; i < notebook.getPageCount(); i++)
    {
        if (auto *page = dynamic_cast<SplitContainer *>(notebook.getPageAt(i)))
        {
            out.push_back(page);
        }
    }
    return out;
}

struct TabRef {
    Window *window = nullptr;
    SplitContainer *page = nullptr;
};

TabRef findTab(const QString &id)
{
    for (auto *window : layoutWindows())
    {
        for (auto *page : pagesOf(*window))
        {
            if (tabId(page) == id)
            {
                return {.window = window, .page = page};
            }
        }
    }
    return {};
}

struct SplitRef {
    SplitContainer *page = nullptr;
    Split *split = nullptr;
};

QHash<QString, SplitRef> allSplits()
{
    QHash<QString, SplitRef> out;
    for (auto *window : layoutWindows())
    {
        for (auto *page : pagesOf(*window))
        {
            for (auto *split : page->getSplits())
            {
                out.insert(splitId(split), {.page = page, .split = split});
            }
        }
    }
    return out;
}

QString unknownTab(const QString &id)
{
    return u"No tab with id \"%1\". Ids are in list_tabs and change when "
           u"Chatterino is restarted."_s.arg(id);
}

QString unknownSplit(const QString &id)
{
    return u"No split with id \"%1\". Ids are in list_tabs and change when "
           u"Chatterino is restarted."_s.arg(id);
}

/// Moving and closing splits focuses other splits. This puts the focus of
/// every window back, so the user can keep typing where they were.
class FocusKeeper
{
public:
    FocusKeeper()
    {
        for (auto *window : layoutWindows())
        {
            this->focused_.emplace_back(window, window->focusWidget());
        }
    }

    ~FocusKeeper()
    {
        for (const auto &[window, widget] : this->focused_)
        {
            if (window && widget && widget->window() == window &&
                widget->isVisibleTo(window) && window->focusWidget() != widget)
            {
                widget->setFocus(Qt::OtherFocusReason);
            }
        }
    }

    FocusKeeper(const FocusKeeper &) = delete;
    FocusKeeper(FocusKeeper &&) = delete;
    FocusKeeper &operator=(const FocusKeeper &) = delete;
    FocusKeeper &operator=(FocusKeeper &&) = delete;

private:
    std::vector<std::pair<QPointer<Window>, QPointer<QWidget>>> focused_;
};

QJsonObject splitToJson(Split *split)
{
    auto channel = split->getChannel();
    QJsonObject o{
        {"id", splitId(split)},
        {"channel", channel->getName()},
    };
    if (channel->getLocalizedName() != channel->getName())
    {
        o.insert("displayName", channel->getLocalizedName());
    }

    QJsonArray filters;
    for (const auto &id : split->getFilters())
    {
        auto name = id.toString(QUuid::WithoutBraces);
        for (const auto &filter : *getSettings()->filterRecords.readOnly())
        {
            if (filter->getId() == id)
            {
                name = filter->getName();
                break;
            }
        }
        filters.append(name);
    }
    if (!filters.isEmpty())
    {
        o.insert("filters", filters);
    }
    if (split->getModerationMode())
    {
        o.insert("moderationMode", true);
    }
    if (!split->getStash().empty())
    {
        o.insert("stashedMessages", static_cast<int>(split->getStash().size()));
    }
    return o;
}

/// The layout in the form set_tab_layout accepts
QJsonValue layoutToJson(SplitContainerNode &node, double size)
{
    // Enough digits to restore the layout, without the noise of a resize
    size = std::round(size * 1000) / 1000;
    bool hasSize = size > 0 && size != 1;

    if (node.getType() == SplitContainerNode::Type::Split)
    {
        auto id = splitId(node.getSplit());
        if (!hasSize)
        {
            return id;
        }
        return QJsonObject{{"split", id}, {"size", size}};
    }

    bool vertical =
        node.getType() == SplitContainerNode::Type::VerticalContainer;
    QJsonArray items;
    for (const auto &child : node.getChildren())
    {
        items.append(layoutToJson(*child, vertical
                                              ? child->getVerticalFlex()
                                              : child->getHorizontalFlex()));
    }
    QJsonObject o{
        {"direction", vertical ? "column" : "row"},
        {"items", items},
    };
    if (hasSize)
    {
        o.insert("size", size);
    }
    return o;
}

QJsonValue layoutToJson(SplitContainer *page)
{
    if (page->getSplits().empty())
    {
        return QJsonValue::Null;
    }
    return layoutToJson(*page->getBaseNode(), 1);
}

QJsonObject tabToJson(const TabRef &ref)
{
    auto *tab = ref.page->getTab();
    auto &notebook = ref.window->getNotebook();

    QJsonObject o{
        {"id", tabId(ref.page)},
        {"index", notebook.indexOf(ref.page)},
        {"title", tab->getTitle()},
    };
    if (tab->hasCustomTitle())
    {
        o.insert("automaticTitle", tab->getDefaultTitle());
    }
    if (notebook.getSelectedPage() == ref.page)
    {
        o.insert("selected", true);
    }
    if (!tab->hasHighlightsEnabled())
    {
        o.insert("highlightsEnabled", false);
    }
    if (tab->alwaysShow())
    {
        o.insert("alwaysShow", true);
    }

    QJsonArray splits;
    for (auto *split : ref.page->getSplits())
    {
        splits.append(splitToJson(split));
    }
    o.insert("splits", splits);
    if (splits.size() > 1)
    {
        o.insert("layout", layoutToJson(ref.page));
    }
    return o;
}

bool tabMatches(SplitContainer *page, const QString &needle)
{
    return page->getTab()->getTitle().contains(needle, Qt::CaseInsensitive) ||
           std::ranges::any_of(page->getSplits(), [&](Split *split) {
               auto channel = split->getChannel();
               return channel->getName().contains(needle,
                                                  Qt::CaseInsensitive) ||
                      channel->getLocalizedName().contains(needle,
                                                           Qt::CaseInsensitive);
           });
}

/// Reads an array of ids. Returns an error for anything that isn't a
/// non-empty list of different strings.
QString readIds(const QJsonObject &a, const QString &key, QStringList &out)
{
    for (const auto &value : a.value(key).toArray())
    {
        if (!value.isString())
        {
            return u"\"%1\" must be a list of ids"_s.arg(key);
        }
        if (out.contains(value.toString()))
        {
            return u"\"%1\" is in \"%2\" twice"_s.arg(value.toString(), key);
        }
        out.append(value.toString());
    }
    if (out.isEmpty())
    {
        return u"\"%1\" must be a list with at least one id"_s.arg(key);
    }
    return {};
}

class LayoutParser
{
public:
    /// Returns an error if `value` isn't a valid layout
    QString parse(const QJsonValue &value, SplitArrangement &out, int depth = 0)
    {
        if (depth > MAX_LAYOUT_DEPTH)
        {
            return u"The layout is nested too deeply"_s;
        }
        if (value.isString())
        {
            return this->parseSplit(value.toString(), out);
        }
        if (!value.isObject())
        {
            return u"Every item of a layout must be a split id or an object"_s;
        }

        auto object = value.toObject();
        bool isSplit = object.contains("split");
        for (const auto &key : object.keys())
        {
            bool known = key == u"size" ||
                         (isSplit ? key == u"split"
                                  : key == u"direction" || key == u"items");
            if (!known)
            {
                return u"Unknown field \"%1\" in the layout. An item is "
                       "either {\"split\", \"size\"} or {\"direction\", "
                       u"\"items\", \"size\"}."_s.arg(key);
            }
        }

        double size = 1;
        if (object.contains("size"))
        {
            size = object.value("size").toDouble();
            if (!(size > 0) || size > 10000)
            {
                return u"\"size\" must be a number greater than 0"_s;
            }
        }

        QString error;
        if (isSplit)
        {
            error = this->parseSplit(object.value("split").toString(), out);
        }
        else
        {
            error = this->parseContainer(object, out, depth);
        }
        // After parsing: a container with one item turns into that item
        out.size = size;
        return error;
    }

    const QHash<QString, SplitRef> splits = allSplits();
    QSet<QString> used;

private:
    QString parseSplit(const QString &id, SplitArrangement &out)
    {
        auto it = this->splits.find(id);
        if (it == this->splits.end())
        {
            return unknownSplit(id);
        }
        if (this->used.contains(id))
        {
            return u"Split \"%1\" is in the layout twice"_s.arg(id);
        }
        this->used.insert(id);
        out.split = it->split;
        return {};
    }

    QString parseContainer(const QJsonObject &object, SplitArrangement &out,
                           int depth)
    {
        auto direction = object.value("direction").toString();
        if (direction != u"row" && direction != u"column")
        {
            return u"\"direction\" must be \"row\" (side by side) or "
                   u"\"column\" (on top of each other)"_s;
        }
        auto items = object.value("items").toArray();
        if (items.isEmpty())
        {
            return u"\"items\" must be a list with at least one item"_s;
        }

        out.vertical = direction == u"column";
        for (const auto &item : items)
        {
            SplitArrangement child;
            auto error = this->parse(item, child, depth + 1);
            if (!error.isEmpty())
            {
                return error;
            }
            out.items.push_back(std::move(child));
        }
        if (out.items.size() == 1)
        {
            auto only = std::move(out.items.front());
            out = std::move(only);
        }
        return {};
    }
};

Tool listTabsTool()
{
    return {
        .name = "list_tabs",
        .description =
            "List the tabs of every window in order, with their splits. "
            "\"title\" is what the tab shows; if it was set by hand, "
            "\"automaticTitle\" is the name it would have otherwise (the "
            "channels of its splits). Tabs with more than one split have a "
            "\"layout\" in the form set_tab_layout accepts. Tab and split ids "
            "stay valid until Chatterino is restarted. highlightsEnabled is "
            "only listed when it's off, alwaysShow when it's on.",
        .inputSchema = schema::object({
            {"contains",
             schema::string("Only list tabs whose title or channels contain "
                            "this (case-insensitive), e.g. \"/mentions\". "
                            "\"index\" still counts every tab.")},
        }),
        .run =
            [](const QJsonObject &a, const ToolDone &done) {
                auto needle = args::string(a, "contains");
                QJsonArray windows;
                for (auto *window : layoutWindows())
                {
                    QJsonArray tabs;
                    for (auto *page : pagesOf(*window))
                    {
                        if (needle.isEmpty() || tabMatches(page, needle))
                        {
                            tabs.append(
                                tabToJson({.window = window, .page = page}));
                        }
                    }
                    auto &notebook = window->getNotebook();
                    windows.append(QJsonObject{
                        {"window", windowName(*window)},
                        {"tabCount", notebook.getPageCount()},
                        {"orderLocked", notebook.isNotebookLayoutLocked()},
                        {"tabs", tabs},
                    });
                }
                done(ToolResult::ok(QJsonObject{{"windows", windows}}));
            },
    };
}

Tool updateTabsTool()
{
    return {
        .name = "update_tabs",
        .description =
            "Rename tabs or change their options. Only the given fields "
            "change. Nothing is changed if any entry is invalid. The result "
            "has the previous values in \"previous\", which can be passed "
            "as \"tabs\" to undo the change.",
        .inputSchema = schema::object(
            {
                {"tabs",
                 schema::array(
                     "The tabs to change",
                     schema::object(
                         {
                             {"id", schema::string("Tab id from list_tabs")},
                             {"title",
                              schema::string(
                                  "The new name. An empty string goes back to "
                                  "the automatic name, which follows the "
                                  "channels of the tab's splits.")},
                             {"highlightsEnabled",
                              schema::boolean("Whether new messages and "
                                              "highlights color the tab")},
                             {"alwaysShow",
                              schema::boolean(
                                  "Show the tab even when only live tabs are "
                                  "shown")},
                         },
                         {"id"}))},
            },
            {"tabs"}),
        .changesSettings = true,
        .run =
            [](const QJsonObject &a, const ToolDone &done) {
                struct Change {
                    SplitContainer *page;
                    QJsonObject values;
                };
                std::vector<Change> changes;
                QSet<QString> seen;

                for (const auto &value : a.value("tabs").toArray())
                {
                    auto object = value.toObject();
                    auto id = object.take("id").toString();
                    auto ref = findTab(id);
                    if (!ref.page)
                    {
                        done(ToolResult::fail(unknownTab(id)));
                        return;
                    }
                    if (seen.contains(id))
                    {
                        done(ToolResult::fail(
                            u"Tab \"%1\" is listed twice"_s.arg(id)));
                        return;
                    }
                    seen.insert(id);

                    if (object.isEmpty())
                    {
                        done(ToolResult::fail(
                            u"Nothing to change for tab \"%1\""_s.arg(id)));
                        return;
                    }
                    for (auto it = object.begin(); it != object.end(); ++it)
                    {
                        bool valid = it.key() == u"title"
                                         ? it.value().isString()
                                         : (it.key() == u"highlightsEnabled" ||
                                            it.key() == u"alwaysShow") &&
                                               it.value().isBool();
                        if (!valid)
                        {
                            done(ToolResult::fail(
                                u"Invalid field \"%1\" for tab \"%2\". "
                                "Fields are title (string), highlightsEnabled "
                                u"(boolean) and alwaysShow (boolean)."_s.arg(
                                    it.key(), id)));
                            return;
                        }
                    }
                    changes.push_back({.page = ref.page, .values = object});
                }
                if (changes.empty())
                {
                    done(ToolResult::fail(
                        u"\"tabs\" must be a list with at least one tab"_s));
                    return;
                }

                QJsonArray changed;
                QJsonArray previous;
                for (const auto &[page, values] : changes)
                {
                    auto *tab = page->getTab();
                    QJsonObject before{{"id", tabId(page)}};
                    if (values.contains("title"))
                    {
                        before.insert("title", tab->getCustomTitle());
                        tab->setCustomTitle(values.value("title")
                                                .toString()
                                                .replace('\n', ' ')
                                                .trimmed());
                    }
                    if (values.contains("highlightsEnabled"))
                    {
                        before.insert("highlightsEnabled",
                                      tab->hasHighlightsEnabled());
                        tab->setHighlightsEnabled(
                            values.value("highlightsEnabled").toBool());
                    }
                    if (values.contains("alwaysShow"))
                    {
                        before.insert("alwaysShow", tab->alwaysShow());
                        tab->setAlwaysShow(values.value("alwaysShow").toBool());
                    }
                    previous.append(before);
                    changed.append(QJsonObject{
                        {"id", tabId(page)},
                        {"title", tab->getTitle()},
                        {"highlightsEnabled", tab->hasHighlightsEnabled()},
                        {"alwaysShow", tab->alwaysShow()},
                    });
                }

                // alwaysShow changes which tabs are visible
                for (auto *window : layoutWindows())
                {
                    window->getNotebook().refresh();
                }
                getApp()->getWindows()->queueSave();

                done(ToolResult::ok(QJsonObject{
                    {"ok", true},
                    {"tabs", changed},
                    {"previous", previous},
                }));
            },
    };
}

Tool moveTabsTool()
{
    return {
        .name = "move_tabs",
        .description =
            "Change the order of tabs. The given tabs are placed next to each "
            "other, in the given order, at the given place; the other tabs "
            "keep their order. To set the whole order, pass every tab of the "
            "window with position 0. The result has the previous order in "
            "\"previousOrder\", which undoes the change that way.",
        .inputSchema = schema::object(
            {
                {"tabs",
                 schema::array("Tab ids from list_tabs, all from one window",
                               schema::string("Tab id"))},
                {"position",
                 schema::integer("Index the first of these tabs should end up "
                                 "at, starting at 0. -1 puts them at the end. "
                                 "Give exactly one of position, before and "
                                 "after.")},
                {"before", schema::string("Put them before the tab with this "
                                          "id")},
                {"after",
                 schema::string("Put them after the tab with this id")},
            },
            {"tabs"}),
        .changesSettings = true,
        .run =
            [](const QJsonObject &a, const ToolDone &done) {
                QStringList ids;
                auto error = readIds(a, u"tabs"_s, ids);
                if (!error.isEmpty())
                {
                    done(ToolResult::fail(error));
                    return;
                }

                Window *window = nullptr;
                std::vector<SplitContainer *> moved;
                for (const auto &id : ids)
                {
                    auto ref = findTab(id);
                    if (!ref.page)
                    {
                        done(ToolResult::fail(unknownTab(id)));
                        return;
                    }
                    if (window != nullptr && ref.window != window)
                    {
                        done(ToolResult::fail(
                            u"The tabs must all be in the same window"_s));
                        return;
                    }
                    window = ref.window;
                    moved.push_back(ref.page);
                }

                auto &notebook = window->getNotebook();
                if (notebook.isNotebookLayoutLocked())
                {
                    done(ToolResult::fail(
                        u"The tab order is locked. Ask the user to turn off "
                        "\"Lock Tab Layout\" in the right-click menu of the "
                        u"tab bar."_s));
                    return;
                }

                auto order = pagesOf(*window);
                QJsonArray previousOrder;
                for (auto *page : order)
                {
                    previousOrder.append(tabId(page));
                }
                std::erase_if(order, [&](auto *page) {
                    return std::ranges::find(moved, page) != moved.end();
                });

                auto hasPosition = a.value("position").isDouble();
                auto before = args::string(a, "before");
                auto after = args::string(a, "after");
                if (int(hasPosition) + int(!before.isEmpty()) +
                        int(!after.isEmpty()) !=
                    1)
                {
                    done(ToolResult::fail(u"Give exactly one of \"position\", "
                                          u"\"before\" and \"after\""_s));
                    return;
                }

                auto target = order.end();
                if (hasPosition)
                {
                    auto position = args::integer(a, "position", -2);
                    auto last = static_cast<int>(order.size());
                    if (position < -1 || position > last)
                    {
                        done(ToolResult::fail(
                            u"\"position\" must be between 0 and %1, or -1 "
                            u"for the end"_s.arg(last)));
                        return;
                    }
                    if (position >= 0)
                    {
                        target = order.begin() + position;
                    }
                }
                else
                {
                    const auto &id = before.isEmpty() ? after : before;
                    target = std::ranges::find_if(order, [&](auto *page) {
                        return tabId(page) == id;
                    });
                    if (target == order.end())
                    {
                        done(ToolResult::fail(
                            ids.contains(id)
                                ? u"Tab \"%1\" can't be moved next to itself"_s
                                      .arg(id)
                                : u"No tab with id \"%1\" in that window"_s.arg(
                                      id)));
                        return;
                    }
                    if (before.isEmpty())
                    {
                        ++target;
                    }
                }
                order.insert(target, moved.begin(), moved.end());

                QJsonArray newOrder;
                for (int i = 0; i < static_cast<int>(order.size()); i++)
                {
                    auto *page = order[i];
                    if (notebook.indexOf(page) != i)
                    {
                        notebook.rearrangePage(page, i);
                    }
                    newOrder.append(QJsonObject{
                        {"id", tabId(page)},
                        {"title", page->getTab()->getTitle()},
                    });
                }

                done(ToolResult::ok(QJsonObject{
                    {"ok", true},
                    {"order", newOrder},
                    {"previousOrder", previousOrder},
                }));
            },
    };
}

Tool setTabLayoutTool()
{
    return {
        .name = "set_tab_layout",
        .description =
            "Arrange and resize the splits of a tab. The splits themselves "
            "are kept (messages, filters, typed text). The layout is a split "
            "id, or {\"direction\": \"row\" (side by side) or \"column\" (on "
            "top of each other), \"items\": [...]} where each item is again a "
            "split id, {\"split\": id, \"size\": n} or a nested row or "
            "column, which can have a \"size\" too. Sizes are relative to the "
            "other items of the same row or column; the default is 1. "
            "Example: chat on the left, twice as wide as two splits stacked "
            "on the right: {\"direction\": \"row\", \"items\": [{\"split\": "
            "\"s1\", \"size\": 2}, {\"direction\": \"column\", \"items\": "
            "[\"s2\", \"s3\"]}]}.\n\n"
            "The layout must contain every split of the tab (close_splits "
            "removes splits). Splits of other tabs can be included to move "
            "them into this tab. The result has the previous layouts of all "
            "changed tabs in \"previous\". To undo the change, call this tool "
            "with each of them in that order.",
        .inputSchema = schema::object(
            {
                {"tab", schema::string("Tab id from list_tabs")},
                {"layout",
                 QJsonObject{
                     {"description", "The new layout, see above"},
                     {"anyOf",
                      QJsonArray{
                          QJsonObject{{"type", "string"}},
                          QJsonObject{{"type", "object"}},
                      }},
                 }},
            },
            {"tab", "layout"}),
        .changesSettings = true,
        .run =
            [](const QJsonObject &a, const ToolDone &done) {
                auto id = args::string(a, "tab");
                auto ref = findTab(id);
                if (!ref.page)
                {
                    done(ToolResult::fail(unknownTab(id)));
                    return;
                }

                LayoutParser parser;
                SplitArrangement arrangement;
                auto error = parser.parse(a.value("layout"), arrangement);
                if (!error.isEmpty())
                {
                    done(ToolResult::fail(error));
                    return;
                }

                QStringList missing;
                for (auto *split : ref.page->getSplits())
                {
                    if (!parser.used.contains(splitId(split)))
                    {
                        missing.append(u"%1 (%2)"_s.arg(
                            splitId(split), split->getChannel()->getName()));
                    }
                }
                if (!missing.isEmpty())
                {
                    done(ToolResult::fail(
                        u"The layout is missing splits of this tab: %1. Use "
                        u"close_splits to remove splits."_s.arg(
                            missing.join(u", "))));
                    return;
                }

                // This tab and the ones splits are taken from
                std::vector<SplitContainer *> affected{ref.page};
                for (const auto &used : std::as_const(parser.used))
                {
                    auto *page = parser.splits.value(used).page;
                    if (std::ranges::find(affected, page) == affected.end())
                    {
                        affected.push_back(page);
                    }
                }
                // Undoing has to start with the tabs that get splits back:
                // this tab's old layout is only complete without them
                QJsonArray previous;
                for (auto *page : affected | std::views::reverse)
                {
                    if (page->getSplits().empty())
                    {
                        continue;
                    }
                    previous.append(QJsonObject{
                        {"tab", tabId(page)},
                        {"layout", layoutToJson(page)},
                    });
                }

                {
                    FocusKeeper keeper;
                    ref.page->arrangeSplits(arrangement);
                }

                QJsonArray tabs;
                for (auto *page : affected)
                {
                    tabs.append(tabToJson(findTab(tabId(page))));
                }
                done(ToolResult::ok(QJsonObject{
                    {"ok", true},
                    {"tabs", tabs},
                    {"previous", previous},
                }));
            },
    };
}

Tool closeSplitsTool()
{
    return {
        .name = "close_splits",
        .description =
            "Close splits, e.g. every /mentions split. This is the same as "
            "closing them by hand: the \"Reopen closed split\" hotkey "
            "(Ctrl+G by default) brings them back one at a time, latest "
            "first, until Chatterino is restarted. Messages only that split "
            "had loaded are gone. A tab stays open without splits if all of "
            "them are closed. Nothing is closed if any id is invalid. To only "
            "get \"/mentions\" out of a tab's name, use update_tabs instead.",
        .inputSchema = schema::object(
            {
                {"splits", schema::array("Split ids from list_tabs",
                                         schema::string("Split id"))},
            },
            {"splits"}),
        .changesSettings = true,
        .run =
            [](const QJsonObject &a, const ToolDone &done) {
                QStringList ids;
                auto error = readIds(a, u"splits"_s, ids);
                if (!error.isEmpty())
                {
                    done(ToolResult::fail(error));
                    return;
                }

                auto splits = allSplits();
                for (const auto &id : ids)
                {
                    if (!splits.contains(id))
                    {
                        done(ToolResult::fail(unknownSplit(id)));
                        return;
                    }
                }

                std::vector<SplitContainer *> affected;
                QJsonArray closed;
                {
                    FocusKeeper keeper;
                    for (const auto &id : ids)
                    {
                        auto ref = splits.value(id);
                        if (std::ranges::find(affected, ref.page) ==
                            affected.end())
                        {
                            affected.push_back(ref.page);
                        }
                        auto info = splitToJson(ref.split);
                        info.insert("tab", tabId(ref.page));
                        closed.append(info);
                        ref.split->actionRequested.invoke(
                            Split::Action::Delete);
                    }
                }

                QJsonArray tabs;
                for (auto *page : affected)
                {
                    tabs.append(tabToJson(findTab(tabId(page))));
                }
                done(ToolResult::ok(QJsonObject{
                    {"ok", true},
                    {"closed", closed},
                    {"tabs", tabs},
                }));
            },
    };
}

}  // namespace

std::vector<Tool> makeLayoutTools()
{
    return {
        listTabsTool(),     updateTabsTool(),  moveTabsTool(),
        setTabLayoutTool(), closeSplitsTool(),
    };
}

}  // namespace chatterino::mcp
