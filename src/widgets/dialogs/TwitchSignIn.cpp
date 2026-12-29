// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/dialogs/TwitchSignIn.hpp"

#include "Application.hpp"
#include "controllers/channelpoints/ChannelPointsAuth.hpp"
#include "controllers/channelpoints/ChannelPointsController.hpp"
#include "util/Clipboard.hpp"
#include "util/WidgetHelpers.hpp"
#include "widgets/splits/ChannelPointsFormat.hpp"

#include <QCursor>
#include <QDesktopServices>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>

#include <utility>

namespace chatterino {

namespace {

QString dimmedCss(QColor color, int alpha)
{
    return QStringLiteral("color: rgba(%1, %2, %3, %4)")
        .arg(color.red())
        .arg(color.green())
        .arg(color.blue())
        .arg(alpha);
}

ChannelPointsAuth *twitchAuth()
{
    return getApp()->getChannelPoints()->auth();
}

}  // namespace

TwitchSignInWidget::TwitchSignInWidget(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(24, 24, 24, 24);
    layout->setSpacing(10);
    layout->addStretch(1);

    this->title_ = new QLabel(this);
    auto titleFont = this->title_->font();
    titleFont.setBold(true);
    titleFont.setPointSizeF(titleFont.pointSizeF() * 1.15);
    this->title_->setFont(titleFont);
    this->title_->setAlignment(Qt::AlignCenter);
    this->title_->setWordWrap(true);
    layout->addWidget(this->title_);

    this->text_ = new QLabel(this);
    this->text_->setAlignment(Qt::AlignCenter);
    this->text_->setWordWrap(true);
    layout->addWidget(this->text_);

    this->code_ = new QLabel(this);
    auto codeFont = QFont("Consolas");
    codeFont.setStyleHint(QFont::Monospace);
    codeFont.setPointSizeF(this->font().pointSizeF() * 2.2);
    codeFont.setBold(true);
    codeFont.setLetterSpacing(QFont::AbsoluteSpacing, 4);
    this->code_->setFont(codeFont);
    this->code_->setAlignment(Qt::AlignCenter);
    this->code_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    this->code_->setContentsMargins(0, 8, 0, 8);
    layout->addWidget(this->code_);

    auto *codeButtons = new QHBoxLayout;
    codeButtons->setSpacing(8);
    codeButtons->addStretch(1);
    this->copyCodeButton_ = new QPushButton("Copy code", this);
    this->openActivateButton_ =
        new QPushButton("Open twitch.tv/activate", this);
    this->openActivateButton_->setDefault(true);
    codeButtons->addWidget(this->copyCodeButton_);
    codeButtons->addWidget(this->openActivateButton_);
    codeButtons->addStretch(1);
    layout->addLayout(codeButtons);

    this->codeHint_ = new QLabel(this);
    this->codeHint_->setAlignment(Qt::AlignCenter);
    this->codeHint_->setWordWrap(true);
    layout->addWidget(this->codeHint_);

    auto *mainButtons = new QHBoxLayout;
    mainButtons->addStretch(1);
    this->connectButton_ = new QPushButton("Connect to Twitch", this);
    this->connectButton_->setMinimumWidth(160);
    this->cancelButton_ = new QPushButton("Cancel", this);
    mainButtons->addWidget(this->connectButton_);
    mainButtons->addWidget(this->cancelButton_);
    mainButtons->addStretch(1);
    layout->addLayout(mainButtons);

    layout->addStretch(2);

    QObject::connect(this->connectButton_, &QPushButton::clicked, this, [] {
        twitchAuth()->startLogin();
    });
    QObject::connect(this->cancelButton_, &QPushButton::clicked, this, [this] {
        twitchAuth()->cancelLogin();
        Q_EMIT this->cancelled();
    });
    QObject::connect(this->copyCodeButton_, &QPushButton::clicked, this,
                     [this] {
                         crossPlatformCopy(this->code_->text());
                         this->copyCodeButton_->setText("Copied");
                         QTimer::singleShot(1500, this->copyCodeButton_,
                                            [button = this->copyCodeButton_] {
                                                button->setText("Copy code");
                                            });
                     });
    QObject::connect(
        this->openActivateButton_, &QPushButton::clicked, this, [this] {
            QDesktopServices::openUrl(
                QUrl(this->verificationUri_.isEmpty()
                         ? QStringLiteral("https://www.twitch.tv/activate")
                         : this->verificationUri_));
        });

    QObject::connect(twitchAuth(), &ChannelPointsAuth::changed, this,
                     &TwitchSignInWidget::refresh);
    this->countdownTimer_.setInterval(1000);
    QObject::connect(&this->countdownTimer_, &QTimer::timeout, this,
                     &TwitchSignInWidget::refresh);

    this->applyColors();
    this->refresh();
}

void TwitchSignInWidget::showEvent(QShowEvent *event)
{
    this->refresh();
    this->countdownTimer_.start();
    QWidget::showEvent(event);
}

void TwitchSignInWidget::hideEvent(QHideEvent *event)
{
    this->countdownTimer_.stop();
    QWidget::hideEvent(event);
}

void TwitchSignInWidget::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    // Can arrive while the labels are still being created.
    if (event->type() == QEvent::PaletteChange && this->codeHint_ != nullptr)
    {
        this->applyColors();
    }
}

void TwitchSignInWidget::applyColors()
{
    const auto text = this->palette().color(QPalette::WindowText);
    this->text_->setStyleSheet(dimmedCss(text, 200));
    this->codeHint_->setStyleSheet(dimmedCss(text, 140));
}

void TwitchSignInWidget::refresh()
{
    const auto auth = twitchAuth()->view();
    const bool awaiting =
        auth.state == ChannelPointsAuthState::AwaitingActivation;

    this->code_->setVisible(awaiting);
    this->copyCodeButton_->setVisible(awaiting);
    this->openActivateButton_->setVisible(awaiting);
    this->codeHint_->setVisible(awaiting);
    this->cancelButton_->setVisible(
        awaiting || auth.state == ChannelPointsAuthState::RequestingCode);
    this->connectButton_->setVisible(auth.state ==
                                     ChannelPointsAuthState::SignedOut);

    switch (auth.state)
    {
        case ChannelPointsAuthState::NoChatterinoAccount:
            this->title_->setText("Not logged in");
            this->text_->setText(
                "Log in to Chatterino with your Twitch account to use channel "
                "points, polls and predictions.");
            break;

        case ChannelPointsAuthState::SignedOut: {
            this->title_->setText("Connect to Twitch");
            QString text =
                "Redeeming rewards, voting in polls and making predictions "
                "need a separate sign-in through Twitch's TV login. You only "
                "do this once for all of them.";
            if (!auth.error.isEmpty())
            {
                text = auth.error + "\n\n" + text;
            }
            this->text_->setText(text);
        }
        break;

        case ChannelPointsAuthState::RequestingCode:
            this->title_->setText("Connect to Twitch");
            this->text_->setText("Getting a code from Twitch…");
            break;

        case ChannelPointsAuthState::AwaitingActivation: {
            this->title_->setText("Enter this code on Twitch");
            this->text_->setText(
                "Open twitch.tv/activate, sign in as the account you use in "
                "Chatterino and enter:");
            this->code_->setText(auth.userCode);
            this->verificationUri_ = auth.verificationUri;
            QString hint =
                QStringLiteral("Waiting for you to confirm on Twitch…");
            if (auth.codeExpiresAt.isValid())
            {
                hint += QStringLiteral(" Code expires in %1.")
                            .arg(channelpoints::format::timeUntil(
                                auth.codeExpiresAt));
            }
            this->codeHint_->setText(hint);
        }
        break;

        case ChannelPointsAuthState::Validating:
            this->title_->setText("Connect to Twitch");
            this->text_->setText("Checking your sign-in…");
            break;

        case ChannelPointsAuthState::SignedIn:
            this->title_->setText("Connected");
            this->text_->setText(
                QStringLiteral("Signed in as @%1.").arg(auth.login));
            break;
    }
}

void TwitchSignInDialog::run(QWidget *context, std::function<void()> action)
{
    if (twitchAuth()->view().state == ChannelPointsAuthState::SignedIn)
    {
        action();
        return;
    }

    // There's only one sign-in, so there's only one of these.
    static QPointer<TwitchSignInDialog> current;
    if (!current.isNull())
    {
        if (current->context_ == context)
        {
            current->action_ = std::move(action);
            if (current->isVisible())
            {
                current->raise();
                current->activateWindow();
            }
            return;
        }
        delete current.data();
    }

    current = new TwitchSignInDialog(context, std::move(action));
    current->followSignIn();
}

TwitchSignInDialog::TwitchSignInDialog(QWidget *context,
                                       std::function<void()> action)
    : BasePopup(
          {
              BaseWindow::DisableLayoutSave,
              BaseWindow::BoundsCheckOnShow,
              BaseWindow::Dialog,
          },
          context)
    , context_(context)
    , action_(std::move(action))
{
    this->setAttribute(Qt::WA_DeleteOnClose);
    this->setWindowTitle(QStringLiteral("Connect to Twitch"));

    auto *layout = new QVBoxLayout(this->getLayoutContainer());
    layout->setContentsMargins(0, 0, 0, 0);
    auto *signIn = new TwitchSignInWidget(this);
    layout->addWidget(signIn);
    this->resize(420, 320);

    QObject::connect(signIn, &TwitchSignInWidget::cancelled, this,
                     &QWidget::close);
    QObject::connect(twitchAuth(), &ChannelPointsAuth::changed, this,
                     &TwitchSignInDialog::followSignIn);
}

void TwitchSignInDialog::followSignIn()
{
    switch (twitchAuth()->view().state)
    {
        case ChannelPointsAuthState::SignedIn:
            QObject::disconnect(twitchAuth(), nullptr, this, nullptr);
            // The action may open a blocking message box, so it can't run
            // while the auth is still telling everyone about the change.
            if (!this->context_.isNull())
            {
                QTimer::singleShot(0, this->context_.data(),
                                   std::exchange(this->action_, {}));
            }
            this->hide();
            this->deleteLater();
            break;

        case ChannelPointsAuthState::Validating:
            // Usually over in a moment, no need to show anything for it.
            break;

        case ChannelPointsAuthState::SignedOut:
            if (!this->loginStarted_)
            {
                // The user already asked for something that needs this, so go
                // straight to the code. Emits changed(), which shows us.
                this->loginStarted_ = true;
                twitchAuth()->startLogin();
            }
            break;

        case ChannelPointsAuthState::NoChatterinoAccount:
        case ChannelPointsAuthState::RequestingCode:
        case ChannelPointsAuthState::AwaitingActivation:
            this->loginStarted_ = true;
            this->present();
            break;
    }
}

void TwitchSignInDialog::present()
{
    if (this->isVisible())
    {
        return;
    }
    widgets::showAndMoveWindowTo(this, QCursor::pos(),
                                 widgets::BoundsChecking::CursorPosition);
}

}  // namespace chatterino
