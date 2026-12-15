// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/helper/EarlierMessagesBar.hpp"

#include "providers/chatarchive/ChatArchive.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "widgets/helper/ChannelView.hpp"

#include <QDateTimeEdit>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QPainter>
#include <QPaintEvent>
#include <QPushButton>
#include <QVBoxLayout>

namespace {

using namespace chatterino;
using chatarchive::EarlierAmount;

constexpr int STATUS_VISIBLE_MS = 6000;
/// Scrolling at the top doesn't start another load this soon after one ended
constexpr qint64 AUTO_LOAD_COOLDOWN_MS = 1500;
/// Chat from shortly before the stream started is part of "the stream"
constexpr qint64 STREAM_START_MARGIN_S = 5 * 60;

QString formatOldest(const QDateTime &oldest)
{
    const auto local = oldest.toLocalTime();
    const auto format = local.date() == QDate::currentDate()
                            ? QStringLiteral("HH:mm")
                            : local.date().year() == QDate::currentDate().year()
                                  ? QStringLiteral("MMM d, HH:mm")
                                  : QStringLiteral("MMM d yyyy, HH:mm");
    return QLocale().toString(local, format);
}

}  // namespace

namespace chatterino {

EarlierMessagesBar::EarlierMessagesBar(ChannelView *view, QWidget *parent)
    : BaseWidget(parent)
    , view_(view)
    , loadButton_(new QPushButton("Load earlier messages", this))
    , menuButton_(new QPushButton(QString(QChar(0x25BE)), this))
    , statusLabel_(new QLabel(this))
{
    this->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto *row = new QHBoxLayout(this);
    row->setContentsMargins(6, 2, 6, 3);
    row->setSpacing(4);
    row->addWidget(this->loadButton_);
    row->addWidget(this->menuButton_);
    row->addWidget(this->statusLabel_, 1);

    this->loadButton_->setCursor(Qt::PointingHandCursor);
    this->loadButton_->setToolTip(
        "Loads the 15 minutes of chat before the oldest message from your "
        "chat archive (at least 200 and at most 5,000 messages).");
    this->menuButton_->setCursor(Qt::PointingHandCursor);
    this->menuButton_->setToolTip("Load a different amount");
    this->menuButton_->setFixedWidth(
        this->menuButton_->fontMetrics().horizontalAdvance("W") * 2 + 8);
    this->statusLabel_->setStyleSheet("color: #adadb8;");
    this->statusLabel_->setTextFormat(Qt::PlainText);
    this->statusLabel_->setSizePolicy(QSizePolicy::Ignored,
                                      QSizePolicy::Preferred);

    QObject::connect(this->loadButton_, &QPushButton::clicked, this, [this] {
        const auto state =
            this->source_.state ? this->source_.state()
                                : chatarchive::EarlierState{};
        if (state.loading)
        {
            if (this->source_.cancel)
            {
                this->source_.cancel();
            }
            return;
        }
        this->loadStandard();
    });
    QObject::connect(this->menuButton_, &QPushButton::clicked, this, [this] {
        this->showMenu();
    });

    this->statusTimer_.setSingleShot(true);
    this->statusTimer_.setInterval(STATUS_VISIBLE_MS);
    QObject::connect(&this->statusTimer_, &QTimer::timeout, this, [this] {
        this->refresh();
    });

    // The view is a sibling owned by the same parent and outlives neither
    // connection holder
    this->connections_.managedConnect(view->atTopChanged, [this](bool) {
        this->refresh();
    });
    this->connections_.managedConnect(view->scrolledUpAtTop, [this] {
        if (!getSettings()->chatArchiveLoadOnScroll || !this->source_.state)
        {
            return;
        }
        if (this->sinceLastLoad_.isValid() &&
            this->sinceLastLoad_.elapsed() < AUTO_LOAD_COOLDOWN_MS)
        {
            return;
        }
        const auto state = this->source_.state();
        if (state.available && !state.loading && !state.full &&
            !state.exhausted)
        {
            this->loadStandard();
        }
    });
    this->connections_.managedConnect(chatarchive::channelsChanged(), [this] {
        this->refresh();
    });

    auto refresh = [this] {
        this->refresh();
    };
    getSettings()->chatArchiveEnabled.connect(refresh, this->connections_,
                                              false);
    getSettings()->chatArchiveLoadOnScroll.connect(refresh, this->connections_,
                                                   false);

    this->hide();
}

void EarlierMessagesBar::setSource(Source source)
{
    this->source_ = std::move(source);
    this->statusTimer_.stop();
    this->wasLoading_ = false;
    this->refresh();
}

void EarlierMessagesBar::refresh()
{
    if (!this->source_.state)
    {
        this->hide();
        return;
    }

    const auto state = this->source_.state();
    if (!state.available)
    {
        this->hide();
        return;
    }

    if (this->wasLoading_ && !state.loading)
    {
        // A load just ended: show how it went for a moment
        this->statusTimer_.start();
        this->sinceLastLoad_.start();
    }
    this->wasLoading_ = state.loading;

    const auto onScroll = getSettings()->chatArchiveLoadOnScroll.getValue();
    const auto atTop = this->view_->isAtTop();
    const auto showResult = this->statusTimer_.isActive();

    bool visible = state.loading || showResult;
    if (onScroll)
    {
        // Nothing to click, so only explain why scrolling up loads nothing
        visible = visible || (atTop && (state.full || state.exhausted));
    }
    else
    {
        visible = visible || atTop;
    }
    if (!visible)
    {
        this->hide();
        return;
    }

    this->loadButton_->setVisible(!onScroll || state.loading);
    this->loadButton_->setText(state.loading ? "Stop"
                                             : "Load earlier messages");
    this->loadButton_->setEnabled(state.loading ||
                                  (!state.full && !state.exhausted));
    this->menuButton_->setVisible(!state.loading);
    this->menuButton_->setEnabled(!state.full && !state.exhausted);

    QStringList parts;
    if (state.loading || (showResult && !state.status.isEmpty()))
    {
        parts.append(state.status);
    }
    else if (state.full)
    {
        parts.append("Message limit reached");
    }
    else if (state.exhausted)
    {
        parts.append("No earlier messages in the archive");
    }
    if (state.oldest.isValid())
    {
        parts.append("oldest: " + formatOldest(state.oldest));
    }
    const auto text = parts.join(QString(" %1 ").arg(QChar(0x00B7)));
    this->statusLabel_->setText(text);
    this->statusLabel_->setToolTip(text);

    this->show();
}

void EarlierMessagesBar::loadStandard()
{
    if (this->source_.load)
    {
        this->source_.load(EarlierAmount::standard());
    }
}

void EarlierMessagesBar::showMenu()
{
    if (!this->source_.load || !this->source_.state)
    {
        return;
    }
    auto *menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    addAmountActions(
        menu, this, this->source_.load,
        this->source_.streamStart ? this->source_.streamStart() : QDateTime(),
        this->source_.state().oldest);
    menu->popup(this->menuButton_->mapToGlobal(
        QPoint(0, this->menuButton_->height())));
}

void EarlierMessagesBar::addAmountActions(
    QMenu *menu, QWidget *dialogParent,
    const std::function<void(const EarlierAmount &)> &load,
    const QDateTime &streamStart, const QDateTime &oldestLoaded)
{
    menu->addAction("15 minutes (200 to 5,000 messages)", [load] {
        load(EarlierAmount::standard());
    });
    menu->addAction("1 hour", [load] {
        load(EarlierAmount::span(60));
    });
    menu->addAction("6 hours", [load] {
        load(EarlierAmount::span(6 * 60));
    });
    menu->addAction("24 hours", [load] {
        load(EarlierAmount::span(24 * 60));
    });
    menu->addSeparator();
    if (streamStart.isValid())
    {
        menu->addAction("Back to the start of the stream", [load, streamStart] {
            load(EarlierAmount::back(
                streamStart.addSecs(-STREAM_START_MARGIN_S)));
        });
    }
    menu->addAction(
        "Back to a date and time...", [load, dialogParent, oldestLoaded] {
            QDialog dialog(dialogParent);
            dialog.setWindowTitle("Load earlier messages");
            auto *layout = new QVBoxLayout(&dialog);
            layout->addWidget(new QLabel(
                "Load everything back to this time, as far as the message "
                "limit of the split allows:"));
            auto *edit = new QDateTimeEdit(&dialog);
            edit->setCalendarPopup(true);
            edit->setDisplayFormat("yyyy-MM-dd HH:mm");
            const auto base = oldestLoaded.isValid()
                                  ? oldestLoaded.toLocalTime()
                                  : QDateTime::currentDateTime();
            edit->setMaximumDateTime(base);
            edit->setDateTime(base.addSecs(-3 * 60 * 60));
            layout->addWidget(edit);
            auto *buttons = new QDialogButtonBox(
                QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
            layout->addWidget(buttons);
            QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog,
                             &QDialog::accept);
            QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog,
                             &QDialog::reject);
            if (dialog.exec() == QDialog::Accepted)
            {
                load(EarlierAmount::back(edit->dateTime()));
            }
        });
    menu->addAction("Everything that fits (up to the message limit)", [load] {
        load(EarlierAmount::fill());
    });
}

void EarlierMessagesBar::paintEvent(QPaintEvent *event)
{
    QPainter painter(this);
    // Same look as the banners between the split header and the chat
    painter.fillRect(event->rect(), this->theme->splits.header.background);
    painter.setPen(this->theme->splits.header.border);
    painter.drawLine(0, this->height() - 1, this->width() - 1,
                     this->height() - 1);
}

void EarlierMessagesBar::scaleChangedEvent(float newScale)
{
    auto font = this->statusLabel_->font();
    font.setPointSizeF(9.0F * newScale);
    this->statusLabel_->setFont(font);
    this->loadButton_->setFont(font);
    this->menuButton_->setFont(font);
    this->menuButton_->setFixedWidth(
        this->menuButton_->fontMetrics().horizontalAdvance("W") * 2 + 8);
}

void EarlierMessagesBar::mousePressEvent(QMouseEvent * /*event*/)
{
    // Accepting the event keeps the split's context menu from opening
}

}  // namespace chatterino
