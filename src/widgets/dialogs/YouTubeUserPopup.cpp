// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/dialogs/YouTubeUserPopup.hpp"

#include "Application.hpp"
#include "common/Literals.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "controllers/hotkeys/HotkeyController.hpp"
#include "controllers/userdata/UserDataController.hpp"
#include "messages/Message.hpp"
#include "providers/youtube/YouTubeChannel.hpp"
#include "singletons/Settings.hpp"
#include "singletons/StreamerMode.hpp"
#include "singletons/Theme.hpp"
#include "util/Clipboard.hpp"
#include "widgets/buttons/LabelButton.hpp"
#include "widgets/buttons/PixmapButton.hpp"
#include "widgets/dialogs/EditUserNotesDialog.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/helper/InvisibleSizeGrip.hpp"
#include "widgets/helper/Line.hpp"
#include "widgets/Label.hpp"
#include "widgets/MarkdownLabel.hpp"
#include "widgets/Scrollbar.hpp"
#include "widgets/splits/Split.hpp"

#include <QDesktopServices>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QStringBuilder>
#include <QStringList>
#include <QUrl>
#include <QVBoxLayout>

#include <utility>

namespace {

using namespace chatterino;

void addCopyable(QHBoxLayout *layout, Label *label, const QString &text,
                 const QString &tooltip)
{
    layout->addWidget(label);
    auto *button = new PixmapButton;
    button->setPixmap(getTheme()->buttons.copy);
    button->setScaleIndependentSize(18, 18);
    button->setDim(DimButton::Dim::Lots);
    button->setToolTip(tooltip);
    QObject::connect(button, &Button::leftClicked, [text] {
        crossPlatformCopy(text);
    });
    layout->addWidget(button);
}

}  // namespace

namespace chatterino {

using namespace literals;

void YouTubeUserPopup::showAtCursor(
    const QString &login, const std::shared_ptr<YouTubeChannel> &channel,
    Split *split)
{
    auto *popup = new YouTubeUserPopup(login, channel, split);
    const QPoint offset(popup->width() / 3, popup->height() / 5);
    popup->moveTo(QCursor::pos() - offset,
                  widgets::BoundsChecking::CursorPosition);
    popup->show();
}

YouTubeUserPopup::YouTubeUserPopup(QString login,
                                   std::shared_ptr<YouTubeChannel> channel,
                                   Split *split)
    : DraggablePopup(getSettings()->autoCloseUserPopup, split)
    , login_(std::move(login))
    , channel_(std::move(channel))
    , split_(split)
    , closeAutomatically_(getSettings()->autoCloseUserPopup)
    , displayName_(u'@' % this->login_)
{
    this->initLayout();
    this->addShortcuts();

    this->setWindowTitle(this->displayName_ % u" - " %
                         this->channel_->getDisplayName());

    this->signalHolder_.managedConnect(
        getApp()->getUserData()->userDataUpdated(), [this] {
            this->updateNotes();
        });
    QObject::connect(getApp()->getStreamerMode(), &IStreamerMode::changed, this,
                     &YouTubeUserPopup::updateNotes);
    this->updateNotes();

    this->signalHolder_.managedConnect(
        this->channel_->messageAppended, [this](const auto &message, auto) {
            if (message->loginName.compare(this->login_, Qt::CaseInsensitive) !=
                0)
            {
                return;
            }
            this->ui_.messages->channel()->addMessage(message,
                                                      MessageContext::Repost);
            this->ui_.messages->show();
            this->ui_.noMessages->hide();
        });
    this->signalHolder_.managedConnect(
        this->channel_->messageReplaced,
        [this](size_t, const auto &message, const auto &replacement) {
            this->ui_.messages->channel()->replaceMessage(message, replacement);
        });
    // A reconnect can add older messages
    this->signalHolder_.managedConnect(this->channel_->filledInMessages,
                                       [this](const auto &, const auto &) {
                                           this->showMessages();
                                       });
    this->showMessages();
    this->adjustSize();
}

void YouTubeUserPopup::initLayout()
{
    const auto author = this->channel_->findAuthor(this->login_);
    if (author)
    {
        this->userID_ = author->channelID;
        this->displayName_ = author->displayName;
    }

    auto *layers = new QGridLayout(this->getLayoutContainer());
    layers->setContentsMargins({});
    auto *layout = new QVBoxLayout;
    layers->addLayout(layout, 0, 0);

    auto *head = new QHBoxLayout;
    layout->addLayout(head);

    this->ui_.avatar = new PixmapButton;
    this->ui_.avatar->setScaleIndependentSize(80, 80);
    this->ui_.avatar->setDim(DimButton::Dim::None);
    this->ui_.avatar->setToolTip("Open channel in browser");
    QObject::connect(this->ui_.avatar, &Button::leftClicked, this,
                     &YouTubeUserPopup::openInBrowser);
    head->addWidget(this->ui_.avatar);
    if (author)
    {
        this->loadAvatar(author->avatarUrl);
    }

    auto *info = new QVBoxLayout;
    head->addLayout(info, 1);

    auto *nameRow = new QHBoxLayout;
    info->addLayout(nameRow);
    auto *name = new Label(this->displayName_);
    name->setFontStyle(FontStyle::UiMediumBold);
    addCopyable(nameRow, name, this->displayName_, "Copy name");
    nameRow->addStretch(1);
    if (this->closeAutomatically_)
    {
        nameRow->addWidget(this->createPinButton());
    }

    if (!this->userID_.isEmpty())
    {
        auto *idRow = new QHBoxLayout;
        info->addLayout(idRow);
        auto *id = new Label(this->userID_);
        QPalette palette;
        palette.setColor(QPalette::WindowText, QColor("#aaa"));
        id->setPalette(palette);
        addCopyable(idRow, id, this->userID_, "Copy channel ID");
        idRow->addStretch(1);
    }

    QStringList roles;
    if (author)
    {
        if (author->isOwner)
        {
            roles.append("Channel owner");
        }
        if (author->isModerator)
        {
            roles.append("Moderator");
        }
        if (author->isVerified)
        {
            roles.append("Verified");
        }
        if (!author->memberBadgeTooltip.isEmpty())
        {
            roles.append(author->memberBadgeTooltip);
        }
    }
    if (!roles.isEmpty())
    {
        info->addWidget(new Label(roles.join(", ")));
    }

    layout->addWidget(new Line(false));

    auto *actions = new QHBoxLayout;
    layout->addLayout(actions);
    actions->addStretch(1);
    auto *open = new LabelButton("Open channel", this);
    QObject::connect(open, &Button::leftClicked, this,
                     &YouTubeUserPopup::openInBrowser);
    actions->addWidget(open);
    if (!this->userID_.isEmpty())
    {
        auto *notes = new LabelButton("Edit notes", this);
        QObject::connect(notes, &Button::leftClicked, this,
                         &YouTubeUserPopup::editNotes);
        actions->addWidget(notes);
    }
    actions->addStretch(1);

    this->ui_.notes = new MarkdownLabel(this, {});
    this->ui_.notes->setShouldElide(true);
    this->ui_.notes->hide();
    layout->addWidget(this->ui_.notes);

    layout->addWidget(new Line(false));

    this->ui_.noMessages = new Label("No messages in this chat");
    this->ui_.noMessages->setSizePolicy(QSizePolicy::Expanding,
                                        QSizePolicy::Expanding);
    layout->addWidget(this->ui_.noMessages, 0, Qt::AlignHCenter);

    this->ui_.messages =
        new ChannelView(this, this->split_, ChannelView::Context::UserCard,
                        getSettings()->scrollbackUsercardLimit);
    this->ui_.messages->setMinimumSize(400, 275);
    this->ui_.messages->setSizePolicy(QSizePolicy::Expanding,
                                      QSizePolicy::Expanding);
    layout->addWidget(this->ui_.messages, 1);

    if (this->closeAutomatically_)
    {
        layers->addWidget(new InvisibleSizeGrip(this), 0, 0,
                          Qt::AlignRight | Qt::AlignBottom);
    }
}

void YouTubeUserPopup::addShortcuts()
{
    HotkeyController::HotkeyMap actions{
        {"delete",
         [this](const std::vector<QString> &) -> QString {
             this->deleteLater();
             return {};
         }},
        {"scrollPage",
         [this](const std::vector<QString> &arguments) -> QString {
             if (arguments.empty())
             {
                 return "scrollPage hotkey called without arguments!";
             }
             auto &scrollbar = this->ui_.messages->getScrollBar();
             scrollbar.offset(arguments[0] == "up" ? -scrollbar.getPageSize()
                                                   : scrollbar.getPageSize());
             return {};
         }},
        {"pin",
         [this](const std::vector<QString> &) -> QString {
             this->togglePinned();
             return {};
         }},

        // These make no sense here
        {"execModeratorAction", nullptr},
        {"reject", nullptr},
        {"accept", nullptr},
        {"openTab", nullptr},
        {"search", nullptr},
    };
    this->shortcuts_ = getApp()->getHotkeys()->shortcutsForCategory(
        HotkeyCategory::PopupWindow, actions, this);
}

void YouTubeUserPopup::windowDeactivationEvent()
{
    if (this->notesDialog_.isNull() || !this->notesDialog_->isVisible())
    {
        DraggablePopup::windowDeactivationEvent();
    }
}

void YouTubeUserPopup::showMessages()
{
    auto filtered = std::make_shared<Channel>(this->channel_->getName(),
                                              Channel::Type::None);
    for (const auto &message : this->channel_->findUserCandidates(this->login_))
    {
        if (message->loginName.compare(this->login_, Qt::CaseInsensitive) == 0)
        {
            filtered->addMessage(message, MessageContext::Repost);
        }
    }
    this->ui_.messages->setChannel(filtered);
    this->ui_.messages->setSourceChannel(this->channel_);

    const bool hasMessages = filtered->hasMessages();
    this->ui_.messages->setVisible(hasMessages);
    this->ui_.noMessages->setVisible(!hasMessages);
}

void YouTubeUserPopup::updateNotes()
{
    const auto user = getApp()->getUserData()->getUser(this->userID_);
    if (this->userID_.isEmpty() || !user || user->notes.trimmed().isEmpty())
    {
        this->ui_.notes->hide();
        return;
    }

    const bool hide = getApp()->getStreamerMode()->isEnabled() &&
                      getSettings()->streamerModeHideUserNotes;
    this->ui_.notes->setText(hide ? u"Notes hidden in streamer mode."_s
                                  : user->notes);
    this->ui_.notes->show();
}

void YouTubeUserPopup::editNotes()
{
    if (this->notesDialog_.isNull())
    {
        this->notesDialog_ = new EditUserNotesDialog(this);
        // The dialog is only used by us
        std::ignore = this->notesDialog_->onOk.connect(
            [userID = this->userID_](const QString &notes) {
                getApp()->getUserData()->setUserNotes(userID, notes);
            });
    }

    const auto user = getApp()->getUserData()->getUser(this->userID_);
    this->notesDialog_->setNotes(user ? user->notes : QString());
    this->notesDialog_->updateWindowTitle(this->displayName_);
    this->notesDialog_->show();
}

void YouTubeUserPopup::loadAvatar(const QString &url)
{
    if (url.isEmpty())
    {
        return;
    }
    NetworkRequest(QUrl(url))
        .caller(this)
        .onSuccess([this](const NetworkResult &result) {
            QPixmap avatar;
            avatar.loadFromData(result.getData());
            this->ui_.avatar->setPixmap(avatar);
        })
        .execute();
}

void YouTubeUserPopup::openInBrowser() const
{
    QDesktopServices::openUrl(QUrl(
        this->userID_.isEmpty()
            ? QString(u"https://www.youtube.com/@" % this->login_)
            : QString(u"https://www.youtube.com/channel/" % this->userID_)));
}

}  // namespace chatterino
