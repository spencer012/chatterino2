// SPDX-FileCopyrightText: 2024 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/splits/SplitInput.hpp"

#include "common/enums/MessageOverflow.hpp"
#include "common/Literals.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/Command.hpp"
#include "controllers/commands/CommandController.hpp"
#include "controllers/completion/TabCompletionModel.hpp"
#ifdef CHATTERINO_WITH_EMOTE_SEARCH
#    include "controllers/emotesearch/EmoteSearch.hpp"
#endif
#include "controllers/hotkeys/Hotkey.hpp"
#include "controllers/hotkeys/HotkeyController.hpp"
#include "controllers/plugins/PluginController.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "messages/MessageElement.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/Channel.hpp"
#include "mocks/EmoteController.hpp"
#include "mocks/Logging.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Fonts.hpp"
#include "singletons/Paths.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/helper/ResizingTextEdit.hpp"
#include "widgets/listview/GenericListView.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/Scrollbar.hpp"
#ifdef CHATTERINO_WITH_EMOTE_SEARCH
#    include "widgets/splits/EmoteSearchPopup.hpp"
#endif
#include "widgets/splits/InputCompletionItem.hpp"
#include "widgets/splits/InputCompletionPopup.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/splits/StashButton.hpp"
#include "widgets/splits/StashPopup.hpp"

#include <QApplication>
#include <QCompleter>
#include <QDebug>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPointer>
#include <QString>
#include <QTest>

#include <initializer_list>
#include <tuple>

using namespace chatterino;
using ::testing::Exactly;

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

    mock::MockTwitchIrcServer twitch;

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

    BttvEmotes bttv;
    FfzEmotes ffz;
    SeventvEmotes seventv;

#ifdef CHATTERINO_HAVE_PLUGINS
    PluginController *getPlugins() override
    {
        return &this->plugins;
    }

    PluginController plugins{this->paths_};
#endif

    ILogging *getChatLogger() override
    {
        return &this->logging;
    }

    mock::EmptyLogging logging;
    HotkeyController hotkeys;
    WindowManager windowManager;
    AccountController accounts;
    CommandController commands;
    mock::EmoteController emotes;

#ifdef CHATTERINO_WITH_EMOTE_SEARCH
    emotesearch::EmoteSearch *getEmoteSearch() override
    {
        return &this->emoteSearch;
    }

    emotesearch::EmoteSearch emoteSearch{this->settings, this->paths_};
#endif
};

class RecordingChannel : public mock::MockChannel
{
public:
    RecordingChannel()
        : mock::MockChannel("forsen")
    {
    }

    void sendMessage(const QString &message) override
    {
        this->sentMessages.append(message);
    }

    QStringList sentMessages;
};

class TestSplitInput : public SplitInput
{
public:
    using SplitInput::insertCompletionText;
    using SplitInput::SplitInput;

    void undoInput()
    {
        this->ui_.textEdit->undo();
    }

    bool completionPopupBlocksSendShortcut(const QString &text)
    {
        this->showCompletionPopup(text, CompletionKind::User);
        QKeyEvent event(QEvent::ShortcutOverride, Qt::Key_Return,
                        Qt::NoModifier);
        event.ignore();
        this->eventFilter(this, &event);
        return event.isAccepted();
    }
};

class SplitInputCompletionTest : public ::testing::Test
{
public:
    MockApplication mockApplication;
    Split split{nullptr};
    TestSplitInput input{&this->split};
};

std::shared_ptr<Message> makeReplyableMessage(QString id, QString user,
                                              const QString &text = "message")
{
    auto message = std::make_shared<Message>();
    message->id = std::move(id);
    message->loginName = user;
    message->displayName = std::move(user);
    message->timestamp = QDateTime::currentDateTime();
    message->elements.emplace_back(
        std::make_unique<TextElement>(text, MessageElementFlag::Text));
    return message;
}

class SplitInputTest
    : public ::testing::TestWithParam<std::tuple<QString, QString>>
{
public:
    SplitInputTest()
        : split(new Split(nullptr))
        , input(this->split)
    {
    }

    MockApplication mockApplication;
    Split *split;
    SplitInput input;
};

}  // namespace

TEST_F(SplitInputCompletionTest, SelectReplyTarget)
{
    auto channel = std::make_shared<TwitchChannel>("test");
    this->split.setChannel(IndirectChannel{channel});

    const auto older = makeReplyableMessage("1", "older");
    auto notReplyable = makeReplyableMessage("2", "system");
    notReplyable->flags.set(MessageFlag::System);
    const auto newer = makeReplyableMessage("3", "newer");
    channel->addMessage(older, MessageContext::Repost);
    channel->addMessage(notReplyable, MessageContext::Repost);
    channel->addMessage(newer, MessageContext::Repost);

    auto &view = this->split.getChannelView();
    auto &input = this->split.getInput();

    // Pressing older without an active reply selects the newest message.
    view.navigateReplyTarget(nullptr, ReplyTargetDirection::Older);
    EXPECT_EQ(input.getInputText(), "@newer ");

    // Skip messages that cannot be replied to.
    view.navigateReplyTarget(newer, ReplyTargetDirection::Older);
    EXPECT_EQ(input.getInputText(), "@older ");

    // Pressing older at the oldest message does nothing.
    view.navigateReplyTarget(older, ReplyTargetDirection::Older);
    EXPECT_EQ(input.getInputText(), "@older ");

    // Pressing newer selects the next replyable message.
    view.navigateReplyTarget(older, ReplyTargetDirection::Newer);
    EXPECT_EQ(input.getInputText(), "@newer ");

    // Moving past the newest replyable message clears the reply.
    view.navigateReplyTarget(newer, ReplyTargetDirection::Newer);
    EXPECT_TRUE(input.getInputText().isEmpty());
}

TEST_F(SplitInputCompletionTest, ReplyTargetScrolling)
{
    auto channel = std::make_shared<TwitchChannel>("test");
    this->split.setChannel(IndirectChannel{channel});
    this->split.resize(500, 300);
    this->split.show();
    auto &view = this->split.getChannelView();
    view.resize(500, 250);
    view.show();

    std::vector<MessagePtr> messages;
    for (int i = 0; i < 30; ++i)
    {
        auto message = makeReplyableMessage(QString::number(i), "user");
        messages.push_back(message);
        channel->addMessage(message, MessageContext::Repost);
    }
    QApplication::processEvents();

    auto &scrollbar = view.getScrollBar();
    ASSERT_GT(scrollbar.getPageSize(), 0);
    scrollbar.scrollToBottom();

    // Navigate far enough back to scroll away from the latest messages.
    view.navigateReplyTarget(nullptr, ReplyTargetDirection::Older);
    for (int i = 29; i > 19; --i)
    {
        view.navigateReplyTarget(messages[i], ReplyTargetDirection::Older);
        QApplication::processEvents();
        QApplication::processEvents();
    }

    ASSERT_LT(scrollbar.getDesiredValue(), scrollbar.getBottom());

    // Moving towards newer messages scrolls only far enough to reveal them.
    bool adjustedScroll = false;
    for (int i = 19; i < 29; ++i)
    {
        const auto previousScroll = scrollbar.getDesiredValue();
        view.navigateReplyTarget(messages[i], ReplyTargetDirection::Newer);
        QApplication::processEvents();
        QApplication::processEvents();

        if (scrollbar.getDesiredValue() > previousScroll)
        {
            adjustedScroll = true;
            EXPECT_LT(scrollbar.getDesiredValue(), i + 1);
        }
    }
    EXPECT_TRUE(adjustedScroll);

    // Cancelling after navigating from the bottom returns to the bottom.
    this->split.getInput().setReply(nullptr);
    QApplication::processEvents();
    EXPECT_GE(scrollbar.getDesiredValue(), scrollbar.getBottom());

    // We do not force the view back to the selected target if the user
    // manually scrolls away
    view.navigateReplyTarget(nullptr, ReplyTargetDirection::Older);
    QApplication::processEvents();
    scrollbar.scrollToTop();
    QApplication::processEvents();
    QApplication::processEvents();
    EXPECT_EQ(scrollbar.getDesiredValue(), scrollbar.getMinimum());

    // After manually scrolling, cancelling the reply does not
    // return the view to the bottom
    this->split.getInput().setReply(nullptr);
    QApplication::processEvents();
    EXPECT_EQ(scrollbar.getDesiredValue(), scrollbar.getMinimum());
}

TEST_F(SplitInputCompletionTest, OversizedReplyTargetAlignsToTop)
{
    auto channel = std::make_shared<TwitchChannel>("test");
    this->split.setChannel(IndirectChannel{channel});
    this->split.resize(500, 300);
    this->split.show();
    auto &view = this->split.getChannelView();
    view.resize(500, 100);
    view.show();

    const auto oversized = makeReplyableMessage(
        "1", "oversized", QString("forsen ").repeated(200));
    const auto newer = makeReplyableMessage("2", "newer");
    channel->addMessage(oversized, MessageContext::Repost);
    channel->addMessage(newer, MessageContext::Repost);
    QApplication::processEvents();

    auto &scrollbar = view.getScrollBar();
    scrollbar.scrollToBottom();

    // An oversized target cannot be fully shown, so align it to the top.
    view.navigateReplyTarget(nullptr, ReplyTargetDirection::Older);
    view.navigateReplyTarget(newer, ReplyTargetDirection::Older);
    QApplication::processEvents();
    QApplication::processEvents();

    EXPECT_EQ(scrollbar.getDesiredValue(), scrollbar.getMinimum());
}

TEST(SplitInput, SetWhisperTarget)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    input.insertText("please stop whispering me");
    auto cursor = edit->textCursor();
    cursor.setPosition(6);
    cursor.setPosition(11, QTextCursor::KeepAnchor);
    edit->setTextCursor(cursor);

    // Prepending keeps existing input text, and does not replace selected text
    input.setWhisperTarget("forsen");
    EXPECT_EQ(input.getInputText(), "/w forsen please stop whispering me");
    EXPECT_EQ(edit->textCursor().position(), input.getInputText().size());

    // Undo removes the prefix without clearing undo history
    input.undoInput();
    EXPECT_EQ(input.getInputText(), "please stop whispering me");
    input.undoInput();
    EXPECT_TRUE(input.getInputText().isEmpty());
}

TEST(SplitInput, SetWhisperTargetWithEmptyInput)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};

    input.setWhisperTarget("forsen");
    EXPECT_EQ(input.getInputText(), "/w forsen ");
}

TEST(SplitInput, RepeatedWhisperTarget)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};

    input.insertText("please stop whispering me");
    input.setWhisperTarget("forsen");
    input.setWhisperTarget("forsen");
    EXPECT_EQ(input.getInputText(), "/w forsen please stop whispering me");
}

TEST(SplitInput, ChangeWhisperTarget)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};

    input.insertText(".w pajlada FeelsDankMan");
    input.setWhisperTarget("forsen");
    EXPECT_EQ(input.getInputText(), "/w forsen FeelsDankMan");

    input.undoInput();
    EXPECT_EQ(input.getInputText(), ".w pajlada FeelsDankMan");
}

TEST(SplitInput, SetWhisperTargetWithoutMessage)
{
    MockApplication app;
    Split split{nullptr};
    TestSplitInput input{&split};

    for (const auto &text : {"/w", "/w ", "/w pajlada", ".w pajlada "})
    {
        input.setInputText(text);
        input.setWhisperTarget("forsen");
        EXPECT_EQ(input.getInputText(), "/w forsen ") << text;
    }
}

namespace chatterino {

class PopupCycleFixture : public ::testing::Test
{
public:
    PopupCycleFixture()
        : input(this->split.getInput())
    {
        // Settings persist across tests in one process, and an earlier test
        // leaves this off. These tests expect the default.
        this->app.settings.mentionUsersWithComma = true;
    }

    void setChannel(ChannelPtr channel)
    {
        this->split.setChannel(IndirectChannel(std::move(channel)));
        this->split.show();
    }

    void setChatters(std::initializer_list<QString> names)
    {
        auto channel = std::make_shared<TwitchChannel>("forsen");
        for (const auto &name : names)
        {
            channel->addRecentChatter(name);
        }
        this->setChannel(channel);
    }

    void setEmotes(std::initializer_list<QString> names, bool zeroWidth = false)
    {
        auto emotes = std::make_shared<EmoteMap>();
        for (const auto &name : names)
        {
            auto emote = std::make_shared<Emote>();
            emote->name = EmoteName{name};
            emote->zeroWidth = zeroWidth;
            emotes->emplace(emote->name, std::move(emote));
        }
        auto channel = std::make_shared<TwitchChannel>("forsen");
        channel->setBttvEmotes(std::move(emotes));
        this->setChannel(channel);
    }

    ResizingTextEdit *edit() const
    {
        return this->input.ui_.textEdit;
    }

    InputCompletionPopup *popup()
    {
        return this->input.inputCompletionPopup_;
    }

#ifdef CHATTERINO_WITH_EMOTE_SEARCH
    EmoteSearchPopup *openEmoteSearch() const
    {
        this->input.openEmoteSearch();
        return this->input.findChild<EmoteSearchPopup *>();
    }
#endif

    void showUserPopup(const QString &text)
    {
        this->input.showCompletionPopup(text, CompletionKind::User);
    }

    GenericListView *list()
    {
        auto *result = this->popup();
        return result ? result->ui_.listView : nullptr;
    }

    void pressTab() const
    {
        QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier, "\t");
        QApplication::sendEvent(this->edit(), &tab);
    }

    void pressBacktab() const
    {
        QKeyEvent backtab(QEvent::KeyPress, Qt::Key_Backtab, Qt::ShiftModifier);
        QApplication::sendEvent(this->edit(), &backtab);
    }

    /// Sends the key like a real key press, so shortcuts are triggered
    void press(Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
    {
        QKeyEvent press(QEvent::KeyPress, key, modifiers);
        QApplication::sendEvent(this->edit(), &press);
        QKeyEvent release(QEvent::KeyRelease, key, modifiers);
        QApplication::sendEvent(this->edit(), &release);
        QApplication::processEvents();
    }

    void pressStash()
    {
        this->press(Qt::Key_S, Qt::ControlModifier);
    }

    void pressOpenStash()
    {
        this->press(Qt::Key_S, Qt::ControlModifier | Qt::ShiftModifier);
    }

    void focusInput()
    {
        QApplication::setActiveWindow(&this->split);
        this->edit()->setFocus();
        QApplication::processEvents();
    }

    /// The "minimal" platform gives the focus to a popup when it's first shown
    void prepareStashPopup()
    {
        this->pressOpenStash();
        ASSERT_NE(this->stashPopup(), nullptr);
        this->stashPopup()->hide();
        this->focusInput();
        ASSERT_TRUE(this->edit()->hasFocus());
    }

    StashButton *stashButton() const
    {
        return this->input.ui_.stashButton;
    }

    bool stashPopupVisible() const
    {
        return this->input.stashPopup_ && this->input.stashPopup_->isVisible();
    }

    StashPopup *stashPopup() const
    {
        return this->input.stashPopup_;
    }

    MessagePtr replyTarget() const
    {
        return this->input.replyTarget_;
    }

    QStringList stashTexts() const
    {
        QStringList texts;
        for (const auto &message : this->split.getStash())
        {
            texts.append(message.text);
        }
        return texts;
    }

    MockApplication app;
    Split split{nullptr};
    SplitInput &input;
};

}  // namespace chatterino

TEST_F(SplitInputCompletionTest, EmoteCompletionPreservesUndoHistory)
{
    this->input.insertText("don't ping him :paja");
    ASSERT_EQ("don't ping him :paja", this->input.getInputText());

    this->input.insertCompletionText("pajaGIGA");
    ASSERT_EQ("don't ping him pajaGIGA ", this->input.getInputText());

    this->input.undoInput();
    EXPECT_EQ("don't ping him :paja", this->input.getInputText());
    this->input.undoInput();
    EXPECT_TRUE(this->input.getInputText().isEmpty());
}

TEST_F(SplitInputCompletionTest, UsernameCompletionPreservesUndoHistory)
{
    this->input.insertText("boring game @fors");
    ASSERT_EQ("boring game @fors", this->input.getInputText());

    this->input.insertCompletionText("forsen");
    ASSERT_EQ("boring game @forsen ", this->input.getInputText());

    this->input.undoInput();
    EXPECT_EQ("boring game @fors", this->input.getInputText());
    this->input.undoInput();
    EXPECT_TRUE(this->input.getInputText().isEmpty());
}

TEST_F(SplitInputCompletionTest, EmptyPopupDoesNotBlockSendShortcut)
{
    auto channel = std::make_shared<TwitchChannel>("forsen");
    channel->addRecentChatter("pajlada");
    this->split.setChannel(IndirectChannel{channel});

    // An empty completion popup does not block the send shortcut.
    EXPECT_FALSE(this->input.completionPopupBlocksSendShortcut("@nothing"));

    // A matching completion still takes priority over sending.
    EXPECT_TRUE(this->input.completionPopupBlocksSendShortcut("@paj"));
}

TEST_F(PopupCycleFixture, CustomSendShortcutWorksWithEmptyPopup)
{
    this->app.hotkeys.replaceHotkey(
        "send message",
        std::make_shared<Hotkey>(HotkeyCategory::SplitInput, QKeySequence("F6"),
                                 "sendMessage", std::vector<QString>{},
                                 "send message"));
    this->app.hotkeys.onItemsUpdated.invoke();
    auto channel = std::make_shared<RecordingChannel>();
    this->setChannel(channel);
    QApplication::setActiveWindow(&this->split);
    this->edit()->setFocus();
    QApplication::processEvents();
    ASSERT_TRUE(this->edit()->hasFocus());

    const auto pressSend = [this] {
        QKeyEvent press(QEvent::KeyPress, Qt::Key_F6, Qt::NoModifier);
        QApplication::sendEvent(this->edit(), &press);
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_F6, Qt::NoModifier);
        QApplication::sendEvent(this->edit(), &release);
        QApplication::processEvents();
    };

    // The custom binding sends normally without a popup
    this->input.insertText("hello");
    pressSend();
    ASSERT_EQ(channel->sentMessages, QStringList{"hello"});
    ASSERT_TRUE(this->input.getInputText().isEmpty());

    // An empty popup doesn't block the custom send binding
    this->input.insertText("@zznothingmatches");
    this->showUserPopup("@zznothingmatches");
    ASSERT_NE(this->popup(), nullptr);
    QApplication::setActiveWindow(&this->split);
    this->edit()->setFocus();
    this->popup()->show();
    ASSERT_TRUE(this->edit()->hasFocus());
    ASSERT_TRUE(this->popup()->isVisible());
    ASSERT_EQ(this->list()->model()->rowCount(), 0);
    pressSend();
    EXPECT_EQ(channel->sentMessages,
              (QStringList{"hello", "@zznothingmatches"}));
    EXPECT_TRUE(this->input.getInputText().isEmpty());
}

TEST_F(PopupCycleFixture, CrowdCopySendsOnEnter)
{
    auto channel = std::make_shared<RecordingChannel>();
    this->setChannel(channel);
    QApplication::setActiveWindow(&this->split);
    this->edit()->setFocus();
    QApplication::processEvents();
    ASSERT_TRUE(this->edit()->hasFocus());

    this->input.insertText("hello");
    this->split.setCrowdCopyMode(true);
    ASSERT_TRUE(this->split.getCrowdCopyMode());
    ASSERT_EQ(this->input.getInputText(), "hello");
    // The user can't edit the predicted message
    EXPECT_TRUE(this->edit()->isReadOnly());

    QKeyEvent press(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r");
    QApplication::sendEvent(this->edit(), &press);
    QApplication::processEvents();
    EXPECT_EQ(channel->sentMessages, QStringList{"hello"});

    // Crowd Copy continues in the next channel, still without editing
    this->setChannel(std::make_shared<RecordingChannel>());
    EXPECT_TRUE(this->split.getCrowdCopyMode());
    EXPECT_TRUE(this->edit()->isReadOnly());

    this->split.setCrowdCopyMode(false);
    EXPECT_FALSE(this->edit()->isReadOnly());
}

TEST_F(PopupCycleFixture, StashAndRestore)
{
    auto channel = std::make_shared<RecordingChannel>();
    this->setChannel(channel);
    this->focusInput();
    ASSERT_TRUE(this->edit()->hasFocus());
    EXPECT_FALSE(this->stashButton()->isVisible());

    // Nothing to stash or restore
    this->pressStash();
    EXPECT_TRUE(this->split.getStash().empty());

    this->input.insertText("first");
    this->pressStash();
    EXPECT_TRUE(this->input.getInputText().isEmpty());
    EXPECT_TRUE(this->stashButton()->isVisible());
    EXPECT_EQ(this->stashButton()->count(), 1);

    this->input.insertText("second ");
    this->pressStash();
    EXPECT_EQ(this->stashTexts(), (QStringList{"second ", "first"}));

    // It always puts back the latest one and never opens the menu
    this->pressStash();
    EXPECT_FALSE(this->stashPopupVisible());
    EXPECT_EQ(this->input.getInputText(), "second ");
    EXPECT_EQ(this->stashTexts(), QStringList{"first"});
    this->press(Qt::Key_Return);
    EXPECT_EQ(channel->sentMessages.size(), 1);
    this->pressStash();
    EXPECT_EQ(this->input.getInputText(), "first");
    EXPECT_TRUE(this->split.getStash().empty());
    EXPECT_FALSE(this->stashButton()->isVisible());
}

TEST_F(PopupCycleFixture, StashButtonLeavesTheWidthToTheText)
{
    this->setChannel(std::make_shared<RecordingChannel>());
    this->split.resize(1000, 400);

    const auto settle = [] {
        // Nested layouts are updated one after the other
        for (int i = 0; i < 10; ++i)
        {
            QApplication::sendPostedEvents();
            QApplication::processEvents();
        }
    };
    const auto left = [this](const QWidget *widget) {
        return widget->mapTo(&this->input, QPoint(0, 0)).x();
    };
    const auto textEnd = [&] {
        return left(this->edit()) + this->edit()->width();
    };

    settle();
    ASSERT_GE(this->input.width(), 990);
    EXPECT_GT(textEnd(), 940);

    this->split.setStash({{.text = "1"}});
    settle();
    ASSERT_TRUE(this->stashButton()->isVisible());
    EXPECT_GT(textEnd(), 900);
    EXPECT_LE(textEnd(), left(this->stashButton()));
    EXPECT_GT(left(this->stashButton()) + this->stashButton()->width(), 960);
}

#ifdef CHATTERINO_WITH_EMOTE_SEARCH
TEST_F(PopupCycleFixture, EmoteSearchStaysOpenWithShift)
{
    // Don't start the local model. There's no key, so nothing is requested.
    this->app.settings.emoteSearchBackend = QString("openrouter");

    auto emotes = std::make_shared<EmoteMap>();
    for (const auto *name : {"PogA", "PogB", "PogC"})
    {
        auto emote = std::make_shared<Emote>();
        emote->name = EmoteName{name};
        emote->images = ImageSet{
            Image::fromUrl({QString("http://127.0.0.1:1/%1.png").arg(name)})};
        emotes->emplace(emote->name, std::move(emote));
    }
    auto channel = std::make_shared<TwitchChannel>("forsen");
    channel->setBttvEmotes(std::move(emotes));
    this->setChannel(channel);

    QPointer popup = this->openEmoteSearch();
    ASSERT_TRUE(popup);
    popup->findChild<QLineEdit *>()->setText("Pog");

    auto *list = popup->findChild<GenericListView *>();
    ASSERT_EQ(list->model()->rowCount(), 3);
    const auto settle = [] {
        QApplication::processEvents();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    };
    const auto click = [&](int row, Qt::KeyboardModifiers modifiers) {
        const auto rect = list->visualRect(list->model()->index(row, 0));
        QTest::mouseClick(list->viewport(), Qt::LeftButton, modifiers,
                          rect.center());
        settle();
    };
    settle();

    click(1, Qt::ShiftModifier);
    EXPECT_EQ(this->input.getInputText(), "PogB ");
    ASSERT_TRUE(popup);
    EXPECT_TRUE(popup->isVisible());
    EXPECT_EQ(list->currentIndex().row(), 1);

    click(2, Qt::ShiftModifier);
    EXPECT_EQ(this->input.getInputText(), "PogB PogC ");
    ASSERT_TRUE(popup);
    EXPECT_TRUE(popup->isVisible());

    click(0, Qt::NoModifier);
    EXPECT_EQ(this->input.getInputText(), "PogB PogC PogA ");
    EXPECT_FALSE(popup);

    this->app.settings.emoteSearchBackend = QString("auto");
}
#endif

TEST_F(PopupCycleFixture, StashMenu)
{
    auto channel = std::make_shared<RecordingChannel>();
    this->setChannel(channel);
    this->focusInput();
    this->split.setStash({{.text = "3"}, {.text = "2"}, {.text = "1"}});
    this->prepareStashPopup();

    this->pressOpenStash();
    ASSERT_TRUE(this->stashPopupVisible());
    EXPECT_TRUE(this->edit()->hasFocus());
    EXPECT_EQ(this->stashPopup()->selectedRow(), 0);
    this->pressOpenStash();
    EXPECT_FALSE(this->stashPopupVisible());

    // Escape only closes the menu
    this->input.setReply(makeReplyableMessage("1", "user"));
    this->pressOpenStash();
    this->press(Qt::Key_Escape);
    EXPECT_FALSE(this->stashPopupVisible());
    EXPECT_NE(this->replyTarget(), nullptr);
    this->press(Qt::Key_Escape);
    EXPECT_EQ(this->replyTarget(), nullptr);

    // Delete keeps the menu open
    this->pressOpenStash();
    this->press(Qt::Key_Down);
    EXPECT_EQ(this->stashPopup()->selectedRow(), 1);
    this->press(Qt::Key_Delete);
    EXPECT_TRUE(this->stashPopupVisible());
    EXPECT_EQ(this->stashTexts(), (QStringList{"3", "1"}));
    EXPECT_EQ(this->stashPopup()->selectedRow(), 1);

    // Enter puts back the selected one and doesn't send it
    this->press(Qt::Key_Return);
    EXPECT_FALSE(this->stashPopupVisible());
    EXPECT_EQ(this->input.getInputText(), "1");
    EXPECT_EQ(this->stashTexts(), QStringList{"3"});
    EXPECT_TRUE(channel->sentMessages.isEmpty());

    // It's added to what's already there
    this->pressOpenStash();
    this->press(Qt::Key_Return);
    EXPECT_EQ(this->input.getInputText(), "1 3");

    // Typing closes the menu
    this->pressOpenStash();
    ASSERT_TRUE(this->stashPopupVisible());
    this->input.insertText("x");
    EXPECT_FALSE(this->stashPopupVisible());
}

TEST_F(PopupCycleFixture, StashMenuMouse)
{
    this->setChannel(std::make_shared<RecordingChannel>());
    this->focusInput();
    this->split.setStash({{.text = "3"}, {.text = "2"}, {.text = "1"}});
    this->prepareStashPopup();
    this->pressOpenStash();
    ASSERT_TRUE(this->stashPopupVisible());

    auto *list = this->stashPopup()->findChild<GenericListView *>();
    ASSERT_NE(list, nullptr);
    const auto click = [](QWidget *widget, QPoint pos) {
        for (const auto type :
             {QEvent::MouseButtonPress, QEvent::MouseButtonRelease})
        {
            QMouseEvent event(type, pos, widget->mapToGlobal(pos),
                              Qt::LeftButton,
                              type == QEvent::MouseButtonPress ? Qt::LeftButton
                                                               : Qt::NoButton,
                              Qt::NoModifier);
            QApplication::sendEvent(widget, &event);
        }
        QApplication::processEvents();
    };
    const auto row = [list](int i) {
        return list->visualRect(list->model()->index(i, 0));
    };

    // The cross deletes
    click(list->viewport(),
          row(0).center() + QPoint(row(0).width() / 2 - 5, 0));
    EXPECT_TRUE(this->stashPopupVisible());
    EXPECT_EQ(this->stashTexts(), (QStringList{"2", "1"}));
    EXPECT_TRUE(this->input.getInputText().isEmpty());

    // The rest of the row puts it back
    click(list->viewport(), row(1).center());
    EXPECT_FALSE(this->stashPopupVisible());
    EXPECT_EQ(this->input.getInputText(), "1");

    // The button opens and closes it, a click somewhere else closes it
    const auto button = this->stashButton()->rect().center();
    click(this->stashButton(), button);
    EXPECT_TRUE(this->stashPopupVisible());
    click(this->stashButton(), button);
    EXPECT_FALSE(this->stashPopupVisible());
    click(this->stashButton(), button);
    ASSERT_TRUE(this->stashPopupVisible());
    click(this->split.getChannelView().parentWidget(), {1, 1});
    EXPECT_FALSE(this->stashPopupVisible());
}

TEST_F(PopupCycleFixture, StashReplies)
{
    auto channel = std::make_shared<TwitchChannel>("forsen");
    const auto message = makeReplyableMessage("id-1", "user");
    channel->addMessage(message, MessageContext::Repost);
    this->setChannel(channel);
    this->focusInput();

    // Only "@user" counts as empty
    this->input.setReply(message);
    this->pressStash();
    EXPECT_TRUE(this->split.getStash().empty());

    this->input.insertText("hello");
    ASSERT_EQ(this->input.getInputText(), "@user hello");
    this->pressStash();
    EXPECT_TRUE(this->input.getInputText().isEmpty());
    EXPECT_EQ(this->replyTarget(), nullptr);
    EXPECT_EQ(this->stashTexts(), QStringList{"hello"});

    this->pressStash();
    EXPECT_EQ(this->input.getInputText().trimmed(), "@user hello");
    EXPECT_EQ(this->replyTarget(), message);

    // Another split, like after a restart: found by its ID
    this->pressStash();
    auto stash = stashFromJson(stashToJson(this->split.getStash()));
    ASSERT_EQ(stash.size(), 1);
    EXPECT_EQ(stash[0].replyMessage, nullptr);
    this->split.setStash(stash);
    this->pressStash();
    EXPECT_EQ(this->replyTarget(), message);

    // The message isn't loaded anymore
    this->input.setReply(nullptr);
    this->input.setInputText("");
    stash[0].replyID = "gone";
    this->split.setStash(stash);
    this->pressStash();
    EXPECT_EQ(this->replyTarget(), nullptr);
    EXPECT_EQ(this->input.getInputText().trimmed(), "@user hello");

    // Something without a reply is put into the current reply
    this->input.setInputText("");
    this->split.setStash({{.text = "plain"}});
    this->input.setReply(message);
    this->pressStash();
    EXPECT_EQ(this->input.getInputText(), "@user plain");
    EXPECT_EQ(this->replyTarget(), message);
}

TEST_F(PopupCycleFixture, StashIsNeverCutOff)
{
    const auto old = this->app.settings.messageOverflow.getEnum();
    this->app.settings.messageOverflow = MessageOverflow::Prevent;
    this->setChannel(std::make_shared<TwitchChannel>("forsen"));
    this->focusInput();

    const QString text(400, 'a');
    this->split.setStash({{.text = text}});
    this->prepareStashPopup();
    this->input.insertText(QString(200, 'b'));
    this->pressOpenStash();
    ASSERT_TRUE(this->stashPopupVisible());
    this->press(Qt::Key_Return);
    EXPECT_EQ(this->input.getInputText(), QString(200, 'b'));
    EXPECT_EQ(this->stashTexts(), QStringList{text});

    this->app.settings.messageOverflow = old;
}

TEST_F(PopupCycleFixture, StashIsOffWhereTheInputIsntEditable)
{
    this->setChannel(std::make_shared<RecordingChannel>());
    this->focusInput();
    this->split.setStash({{.text = "kept"}});
    ASSERT_TRUE(this->stashButton()->isVisible());

    this->split.setCrowdCopyMode(true);
    EXPECT_FALSE(this->stashButton()->isVisible());
    this->pressStash();
    this->pressOpenStash();
    EXPECT_FALSE(this->stashPopupVisible());
    EXPECT_EQ(this->stashTexts(), QStringList{"kept"});
    this->split.setCrowdCopyMode(false);
    EXPECT_TRUE(this->stashButton()->isVisible());

    // The stash belongs to the split, not to the channel
    this->setChannel(
        std::make_shared<Channel>("@someone", Channel::Type::YouTube));
    EXPECT_FALSE(this->stashButton()->isVisible());
    this->setChannel(std::make_shared<RecordingChannel>());
    EXPECT_TRUE(this->stashButton()->isVisible());
    EXPECT_EQ(this->stashTexts(), QStringList{"kept"});
    EXPECT_EQ(this->split.buildDescriptor().stash_.size(), 1);
}

TEST_F(PopupCycleFixture, YouTubeIsReadOnly)
{
    auto twitch = std::make_shared<RecordingChannel>();
    this->setChannel(twitch);
    this->split.setCrowdCopyMode(true);
    ASSERT_TRUE(this->split.getCrowdCopyMode());

    this->setChannel(std::make_shared<Channel>("@someone",
                                               Channel::Type::YouTube));
    EXPECT_FALSE(this->split.getCrowdCopyMode());
    EXPECT_TRUE(this->edit()->isReadOnly());
    this->input.insertText("hello");
    EXPECT_TRUE(this->input.getInputText().isEmpty());

    this->setChannel(twitch);
    EXPECT_FALSE(this->edit()->isReadOnly());
    this->input.insertText("hello");
    EXPECT_EQ(this->input.getInputText(), "hello");
}

TEST_F(PopupCycleFixture, UsernameSelectionCyclesWithTab)
{
    this->setChatters({"zzpopupfirst", "zzpopupsecond"});
    ASSERT_NE(this->edit(), nullptr);

    this->input.insertText("@zzpopup");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(this->popup()->isVisible());
    ASSERT_EQ(list->model()->rowCount(), 2);
    list->setCurrentIndex(list->model()->index(1, 0));
    const auto *selected = dynamic_cast<const InputCompletionItem *>(
        GenericListItem::fromVariant(list->currentIndex().data()));
    ASSERT_NE(selected, nullptr);
    const auto selectedText = "@" + selected->insertionText() + ", ";

    // The first tab accepts the selected username
    this->pressTab();
    const auto first = this->input.getInputText();
    EXPECT_EQ(first, selectedText);

    // Further tabs cycle through the popup usernames
    this->pressTab();
    const auto second = this->input.getInputText();
    EXPECT_TRUE(second == "@zzpopupfirst, " || second == "@zzpopupsecond, ");
    EXPECT_NE(second, first);
    this->pressTab();
    EXPECT_EQ(this->input.getInputText(), first);
    this->pressBacktab();
    EXPECT_EQ(this->input.getInputText(), second);
}

TEST_F(PopupCycleFixture, EnterAcceptanceCyclesWithTab)
{
    this->setChatters({"zzpopupfirst", "zzpopupsecond"});
    this->input.insertText("@zzpopup");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->model()->rowCount(), 2);
    list->setCurrentIndex(list->model()->index(1, 0));

    // Enter accepts the popup item and tab continues through its list
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r");
    QApplication::sendEvent(this->edit(), &enter);
    const auto first = this->input.getInputText();
    EXPECT_TRUE(first == "@zzpopupfirst, " || first == "@zzpopupsecond, ");
    this->pressTab();
    EXPECT_NE(this->input.getInputText(), first);
}

TEST_F(PopupCycleFixture, OneCharacterSelectionCyclesAfterClick)
{
    this->setEmotes({"⚽", "⚽more"}, true);
    this->input.insertText(":~⚽");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->model()->rowCount(), 2);
    const auto *first = dynamic_cast<const InputCompletionItem *>(
        GenericListItem::fromVariant(list->model()->index(0, 0).data()));
    ASSERT_NE(first, nullptr);
    const auto selection = list->model()->index(
        first->insertionText() == QString::fromUtf8("⚽") ? 0 : 1, 0);
    const auto *selected = dynamic_cast<const InputCompletionItem *>(
        GenericListItem::fromVariant(selection.data()));
    ASSERT_NE(selected, nullptr);
    ASSERT_EQ(selected->insertionText(), QString::fromUtf8("⚽"));

    // Clicking a one-character result still allows tab to choose the next
    list->setCurrentIndex(selection);
    Q_EMIT list->clicked(selection);
    EXPECT_EQ(this->input.getInputText(), QString::fromUtf8("⚽ "));
    this->pressTab();
    EXPECT_EQ(this->input.getInputText(), QString::fromUtf8("⚽more "));
}

TEST_F(PopupCycleFixture, CompletionAfterNewlineKeepsPreviousLine)
{
    this->setChatters({"zzpopupfirst", "zzpopupsecond"});
    this->input.insertText("previous\n@zzpopup");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->model()->rowCount(), 2);
    list->setCurrentIndex(list->model()->index(0, 0));

    // Cycling a completion on a new line keeps the text before the newline
    this->pressTab();
    const auto first = this->input.getInputText();
    ASSERT_TRUE(first.startsWith("previous\n@"));
    this->pressTab();
    const auto second = this->input.getInputText();
    EXPECT_TRUE(second.startsWith("previous\n@"));
    EXPECT_NE(second, first);
}

TEST_F(PopupCycleFixture, DuplicateEmoteNamesCycleOnce)
{
    this->setEmotes({"zzdupone", "zzduptwo"});
    auto duplicate = std::make_shared<Emote>();
    duplicate->name = EmoteName{"zzdupone"};
    auto globalEmotes = std::make_shared<EmoteMap>();
    globalEmotes->emplace(duplicate->name, duplicate);
    this->app.bttv.setEmotes(std::move(globalEmotes));

    this->input.insertText(":zzdup");
    auto *list = this->list();
    ASSERT_NE(list, nullptr);
    // The same emote name appears in both the channel and global results
    ASSERT_EQ(list->model()->rowCount(), 3);

    int lastDuplicateRow = -1;
    int duplicateCount = 0;
    for (int row = 0; row < list->model()->rowCount(); ++row)
    {
        const auto *item = dynamic_cast<const InputCompletionItem *>(
            GenericListItem::fromVariant(list->model()->index(row, 0).data()));
        ASSERT_NE(item, nullptr);
        if (item->insertionText() == "zzdupone")
        {
            lastDuplicateRow = row;
            ++duplicateCount;
        }
    }
    ASSERT_EQ(duplicateCount, 2);
    ASSERT_GE(lastDuplicateRow, 0);
    list->setCurrentIndex(list->model()->index(lastDuplicateRow, 0));

    // Selecting a duplicate skips the other copy on the next tab
    this->pressTab();
    EXPECT_EQ(this->input.getInputText(), "zzdupone ");
    this->pressTab();
    EXPECT_EQ(this->input.getInputText(), "zzduptwo ");
}

TEST_F(SplitInputCompletionTest, TabCompletionPreservesUndoHistory)
{
    ResizingTextEdit edit;
    QCompleter completer;
    edit.setCompleter(&completer);
    edit.insertPlainText("UR DONE BA");

    Q_EMIT completer.highlighted(QString("BAND "));
    ASSERT_EQ("UR DONE BAND ", edit.toPlainText());

    edit.undo();
    EXPECT_EQ("UR DONE BA", edit.toPlainText());
    edit.undo();
    EXPECT_TRUE(edit.toPlainText().isEmpty());
}

TEST_P(SplitInputTest, Reply)
{
    std::tuple<QString, QString> params = this->GetParam();
    auto [inputText, expected] = params;
    ASSERT_EQ("", this->input.getInputText());
    this->input.setInputText(inputText);
    ASSERT_EQ(inputText, this->input.getInputText());

    auto *message = new Message();
    message->displayName = "forsen";
    auto reply = MessagePtr(message);
    this->input.setReply(reply);
    QString actual = this->input.getInputText();
    ASSERT_EQ(expected, actual) << "Input text after setReply should be '"
                                << expected << "', but got '" << actual << "'";
}

TEST(SplitInput, EscapeCancelsReply)
{
    MockApplication app;
    Split split(nullptr);
    auto &input = split.getInput();
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message);
    input.insertText("FeelsWeirdMan");
    ASSERT_EQ(input.getInputText(), "@forsen FeelsWeirdMan");

    split.show();
    split.activateWindow();
    edit->setFocus();
    QApplication::processEvents();

    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(edit, &escape);
    EXPECT_EQ(input.getInputText(), "FeelsWeirdMan");
}

TEST(SplitInput, ReboundCancelReplyShortcut)
{
    MockApplication app;
    app.hotkeys.replaceHotkey(
        "cancel reply",
        std::make_shared<Hotkey>(HotkeyCategory::SplitInput,
                                 QKeySequence("Ctrl+Alt+Y"), "cancelReply",
                                 std::vector<QString>{}, "cancel reply"));

    Split split(nullptr);
    auto &input = split.getInput();
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message);
    input.insertText("FeelsWeirdMan");

    split.show();
    split.activateWindow();
    edit->setFocus();
    QApplication::processEvents();

    // Escape no longer cancels replies after rebinding
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(edit, &escape);
    EXPECT_EQ(input.getInputText(), "@forsen FeelsWeirdMan");

    QKeyEvent cancel(QEvent::KeyPress, Qt::Key_Y,
                     Qt::ControlModifier | Qt::AltModifier);
    QApplication::sendEvent(edit, &cancel);
    EXPECT_EQ(input.getInputText(), "FeelsWeirdMan");
}

TEST(SplitInput, EscapeClosesCompletionWithoutCancellingReply)
{
    MockApplication app;
    app.settings.emoteCompletionWithColon = true;
    Split split(nullptr);
    auto &input = split.getInput();
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    split.show();
    split.activateWindow();
    edit->setFocus();
    QApplication::processEvents();

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message);
    input.insertText(":forsen");
    auto *window = input.findChild<BaseWindow *>();
    // NOLINTNEXTLINE(clazy-unneeded-cast)
    auto *popup = dynamic_cast<InputCompletionPopup *>(window);
    ASSERT_NE(popup, nullptr);
    ASSERT_TRUE(popup->isVisible());

    // Close completion before cancelling the reply
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(edit, &escape);
    EXPECT_FALSE(popup->isVisible());
    EXPECT_EQ(input.getInputText(), "@forsen :forsen");
}

TEST(SplitInput, ReplyCommandCompletion)
{
    MockApplication app;
    app.commands.items.append(Command{"/slashreplycompletion", "test"});
    app.commands.items.append(Command{".dotreplycompletion", "test"});
    Split split(nullptr);
    SplitInput input(&split);
    auto *textEdit = input.findChild<QTextEdit *>();
    // NOLINTNEXTLINE(clazy-unneeded-cast)
    auto *edit = dynamic_cast<ResizingTextEdit *>(textEdit);
    ASSERT_NE(edit, nullptr);
    mock::MockChannel channel("forsen");
    edit->setCompleter(new QCompleter(channel.completionModel, edit));

    // Slash and dot commands can be completed in replies
    for (const auto &trigger :
         {QString("/slashreplycomp"), QString(".dotreplycomp")})
    {
        auto message = std::make_shared<Message>();
        message->displayName = "forsen";
        input.setInputText("");
        input.setReply(message);
        input.insertText(trigger);

        // Commands are completed at the first word after the reply prefix `@username `
        QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), "@forsen " + trigger + "letion ");

        // Commands are not completed later than the first word after the prefix
        input.setInputText("@forsen test " + trigger);
        edit->moveCursor(QTextCursor::End);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), "@forsen test " + trigger);

        // Manually restoring an edited prefix does not restore reply completion
        input.setInputText("@forsenX " + trigger);
        input.setInputText("@forsen " + trigger);
        edit->moveCursor(QTextCursor::End);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), "@forsen " + trigger);

        // Normal command completion works after cancelling a reply
        input.setReply(message);
        input.setReply(nullptr);
        input.setInputText(trigger);
        edit->moveCursor(QTextCursor::End);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), trigger + "letion ");
    }
}

TEST(SplitInput, EmptyReplyUsernameCompletion)
{
    MockApplication app;
    app.settings.mentionUsersWithComma = true;
    app.settings.alwaysIncludeBroadcasterInUserCompletions = true;
    app.commands.items.append(Command{"/slashreplycompletion", "test"});
    Split split(nullptr);
    SplitInput input(&split);
    auto *textEdit = input.findChild<QTextEdit *>();
    // NOLINTNEXTLINE(clazy-unneeded-cast)
    auto *edit = dynamic_cast<ResizingTextEdit *>(textEdit);
    ASSERT_NE(edit, nullptr);
    TwitchChannel channel("forsen");
    edit->setCompleter(new QCompleter(channel.completionModel, edit));

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message);

    // Completing the username in an empty reply does not add a comma
    QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
    QApplication::sendEvent(edit, &tab);
    EXPECT_EQ(input.getInputText(), "@forsen ");

    // Reply completion still works after completing the prefix username
    input.insertText("/slashreplycomp");
    QApplication::sendEvent(edit, &tab);
    EXPECT_EQ(input.getInputText(), "@forsen /slashreplycompletion ");
}

TEST(SplitInput, ReplyBodyUsernameCompletion)
{
    MockApplication app;
    Split split(nullptr);
    SplitInput input(&split);
    auto *textEdit = input.findChild<QTextEdit *>();
    // NOLINTNEXTLINE(clazy-unneeded-cast)
    auto *edit = dynamic_cast<ResizingTextEdit *>(textEdit);
    ASSERT_NE(edit, nullptr);
    TwitchChannel channel("forsen");
    channel.addRecentChatter("pajlada");
    edit->setCompleter(new QCompleter(channel.completionModel, edit));

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message);

    for (bool mentionComma : {true, false})
    {
        app.settings.mentionUsersWithComma = mentionComma;

        // The first username in the reply body respects the comma setting
        input.setInputText("@forsen @paj");
        edit->moveCursor(QTextCursor::End);
        EXPECT_TRUE(input.isEditFirstWord());
        QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(),
                  mentionComma ? "@forsen @pajlada, " : "@forsen @pajlada ");

        // Usernames later in the reply body do not get a comma
        input.setInputText("@forsen test @paj");
        edit->moveCursor(QTextCursor::End);
        EXPECT_FALSE(input.isEditFirstWord());
        QApplication::sendEvent(edit, &tab);
        EXPECT_EQ(input.getInputText(), "@forsen test @pajlada ");
    }
}

TEST(SplitInput, ReplyPrefixFormatting)
{
    MockApplication app;
    Split split(nullptr);
    SplitInput input(&split);
    auto *edit = input.findChild<QTextEdit *>();
    ASSERT_NE(edit, nullptr);

    auto message = std::make_shared<Message>();
    message->displayName = "forsen";
    input.setReply(message);
    input.insertText("pretty much everywhere, it's gonna be hot");

    auto prefixFormatting = [&](const QString &prefix) {
        QList<QTextEdit::ExtraSelection> result;
        const auto selections = edit->extraSelections();
        for (const auto &selection : selections)
        {
            if (selection.cursor.selectionStart() == 0 &&
                selection.cursor.selectionEnd() == prefix.size())
            {
                result.append(selection);
            }
        }
        return result;
    };

    // Reply prefix is set when replying
    ASSERT_EQ(prefixFormatting("@forsen ").size(), 1);
    EXPECT_EQ(prefixFormatting("@forsen ").constFirst().cursor.selectedText(),
              "@forsen ");

    // Reply prefix uses the theme's placeholder colour
    EXPECT_EQ(
        prefixFormatting("@forsen ").constFirst().format.foreground().color(),
        app.theme.messages.textColors.chatPlaceholder);

    // The cursor stays in position after the message
    EXPECT_EQ(edit->textCursor().position(), input.getInputText().size());

    // Changing the reply target updates the prefix
    auto other = std::make_shared<Message>();
    other->displayName = "pajlada";
    input.setReply(other);
    ASSERT_EQ(prefixFormatting("@pajlada ").size(), 1);
    EXPECT_EQ(prefixFormatting("@pajlada ").constFirst().cursor.selectedText(),
              "@pajlada ");

    // Editing the prefix invalidates it
    input.setInputText("@pajladaX pajaBing");
    EXPECT_TRUE(prefixFormatting("@pajlada ").isEmpty());

    // Restoring the prefix manually does not restore it on our end
    input.setInputText("@pajlada pajaBing");
    EXPECT_TRUE(prefixFormatting("@pajlada ").isEmpty());

    // Cancelling the reply invalidates the prefix
    input.setReply(message);
    input.setReply(nullptr);
    EXPECT_TRUE(prefixFormatting("@forsen ").isEmpty());

    // Clearing the input invalidates the reply prefix
    input.setReply(message);
    input.setInputText("");
    EXPECT_TRUE(prefixFormatting("@forsen ").isEmpty());
}

INSTANTIATE_TEST_SUITE_P(
    SplitInput, SplitInputTest,
    testing::Values(
        // Ensure message is retained
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "Test message",
            // Expected text after replying to forsen
            "@forsen Test message "),

        // Ensure mention is stripped, no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen",
            // Expected text after replying to forsen
            "@forsen "),

        // Ensure mention with space is stripped, no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen ",
            // Expected text after replying to forsen
            "@forsen "),

        // Ensure mention is stripped, retain message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen Test message",
            // Expected text after replying to forsen
            "@forsen Test message "),

        // Ensure mention with comma is stripped, no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen,",
            // Expected text after replying to forsen
            "@forsen "),

        // Ensure mention with comma is stripped, retain message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen Test message",
            // Expected text after replying to forsen
            "@forsen Test message "),

        // Ensure mention with comma and space is stripped, no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "@forsen, ",
            // Expected text after replying to forsen
            "@forsen "),

        // Ensure it works with no message
        std::make_tuple<QString, QString>(
            // Pre-existing text in the input
            "",
            // Expected text after replying to forsen
            "@forsen ")));
