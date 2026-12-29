// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "widgets/BasePopup.hpp"

#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <functional>

class QLabel;
class QPushButton;

namespace chatterino {

/// The steps of the Twitch sign-in that channel points, poll votes and
/// predictions share (see ChannelPointsAuth): connect button, code to enter on
/// twitch.tv/activate, errors. Follows the sign-in on its own.
class TwitchSignInWidget : public QWidget
{
    Q_OBJECT

public:
    explicit TwitchSignInWidget(QWidget *parent = nullptr);

Q_SIGNALS:
    /// The user pressed cancel.
    void cancelled();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    void refresh();
    void applyColors();

    QLabel *title_{};
    QLabel *text_{};
    QLabel *code_{};
    QLabel *codeHint_{};
    QPushButton *connectButton_{};
    QPushButton *copyCodeButton_{};
    QPushButton *openActivateButton_{};
    QPushButton *cancelButton_{};
    QString verificationUri_;
    /// Keeps the code's countdown current.
    QTimer countdownTimer_;
};

/// The one way to do something that needs the Twitch sign-in. Features call
/// run() and don't deal with the sign-in themselves.
class TwitchSignInDialog : public BasePopup
{
    Q_OBJECT

public:
    /// Runs `action` once the user is signed in.
    ///
    /// - Signed in: right away.
    /// - Stored sign-in still being checked: when that's done.
    /// - Not signed in: shows the sign-in, then runs it.
    ///
    /// `action` is dropped if the user closes the sign-in or `context` is
    /// destroyed. It can run much later, so it has to check again that what it
    /// acts on still exists. Only the latest request is kept.
    static void run(QWidget *context, std::function<void()> action);

private:
    TwitchSignInDialog(QWidget *context, std::function<void()> action);

    void followSignIn();
    void present();

    QPointer<QWidget> context_;
    std::function<void()> action_;
    bool loginStarted_ = false;
};

}  // namespace chatterino
