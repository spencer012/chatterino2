// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "providers/chatarchive/EarlierLoader.hpp"
#include "widgets/BaseWidget.hpp"

#include <pajlada/signals/signalholder.hpp>
#include <QDateTime>
#include <QElapsedTimer>
#include <QTimer>

#include <functional>

class QLabel;
class QMenu;
class QPushButton;

namespace chatterino {

class ChannelView;

/// Bar above a chat view for loading older messages from the chat archive.
///
/// It appears when the view is scrolled to its top. With the "load earlier
/// messages when scrolling to the top" setting it loads by itself and only
/// shows what it is doing.
class EarlierMessagesBar final : public BaseWidget
{
    Q_OBJECT

public:
    /// What the bar acts on. All functions are called on the GUI thread.
    struct Source {
        std::function<chatarchive::EarlierState()> state;
        std::function<void(const chatarchive::EarlierAmount &)> load;
        std::function<void()> cancel;
        /// When the current stream started, invalid if offline or unknown
        std::function<QDateTime()> streamStart;
    };

    EarlierMessagesBar(ChannelView *view, QWidget *parent);

    /// Sets what the bar acts on. An empty source hides the bar.
    void setSource(Source source);

    /// Updates the bar after the state of its source changed
    void refresh();

    /// Adds one action per amount of history to @a menu
    static void addAmountActions(
        QMenu *menu, QWidget *dialogParent,
        const std::function<void(const chatarchive::EarlierAmount &)> &load,
        const QDateTime &streamStart, const QDateTime &oldestLoaded);

protected:
    void paintEvent(QPaintEvent *event) override;
    void scaleChangedEvent(float newScale) override;
    void mousePressEvent(QMouseEvent *event) override;

private:
    void loadStandard();
    void showMenu();

    ChannelView *view_;
    Source source_;

    QPushButton *loadButton_;
    QPushButton *menuButton_;
    QLabel *statusLabel_;

    /// Keeps the result of a load visible for a moment
    QTimer statusTimer_;
    /// Time since the last load ended, to not retry on every scroll step
    QElapsedTimer sinceLastLoad_;
    bool wasLoading_ = false;

    pajlada::Signals::SignalHolder connections_;
};

}  // namespace chatterino
