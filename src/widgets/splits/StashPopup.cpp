// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/splits/StashPopup.hpp"

#include "Application.hpp"
#include "singletons/Fonts.hpp"
#include "singletons/Theme.hpp"
#include "util/LayoutCreator.hpp"
#include "widgets/listview/GenericListItem.hpp"
#include "widgets/listview/GenericListView.hpp"

#include <QApplication>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QTimer>
#include <QToolTip>
#include <QVBoxLayout>

#include <algorithm>

namespace chatterino {

using namespace Qt::StringLiterals;

namespace {

constexpr int MAX_VISIBLE_ROWS = 8;
/// Before scaling
constexpr int ROW_HEIGHT = 24;
constexpr int MARGIN = 7;

QString formatAge(const QDateTime &time)
{
    if (!time.isValid())
    {
        return {};
    }
    const auto minutes = time.secsTo(QDateTime::currentDateTimeUtc()) / 60;
    if (minutes < 1)
    {
        return u"now"_s;
    }
    if (minutes < 60)
    {
        return QString::number(minutes) + 'm';
    }
    if (minutes < 60 * 24)
    {
        return QString::number(minutes / 60) + 'h';
    }
    return QString::number(minutes / (60 * 24)) + 'd';
}

/// The part of a row that deletes the message. It's as wide as it's high.
QRect deleteRect(const QRect &row)
{
    return {row.right() - row.height() + 1, row.top(), row.height(),
            row.height()};
}

class StashItem : public GenericListItem
{
public:
    StashItem(const StashedMessage &message, int height, int margin,
              std::function<void()> action)
        : text_(message.text.simplified())
        , age_(formatAge(message.stashedAt))
        , height_(height)
        , margin_(margin)
        , action_(std::move(action))
    {
        if (message.isReply())
        {
            this->reply_ = u"↩ "_s + message.replyUser;
        }
    }

    void action() override
    {
        // This can delete the item
        const auto action = this->action_;
        action();
    }

    void paint(QPainter *painter, const QRect &rect) const override
    {
        painter->save();
        const auto textColor = getTheme()->window.text;
        auto dimColor = textColor;
        dimColor.setAlphaF(0.55F);
        const QFontMetrics metrics(painter->font());
        constexpr auto align = Qt::AlignLeft | Qt::AlignVCenter;

        const auto cross = deleteRect(rect);
        painter->setPen(dimColor);
        painter->drawText(cross, Qt::AlignCenter, u"×"_s);

        const auto ageWidth = metrics.horizontalAdvance(this->age_);
        QRect text(rect.left() + this->margin_, rect.top(), 0, rect.height());
        text.setRight(cross.left() - ageWidth - this->margin_);
        painter->drawText(
            QRect(cross.left() - ageWidth, rect.top(), ageWidth, rect.height()),
            align, this->age_);

        if (!this->reply_.isEmpty())
        {
            const auto reply = metrics.elidedText(this->reply_, Qt::ElideRight,
                                                  text.width() / 3);
            painter->setPen(getTheme()->accent);
            painter->drawText(text, align, reply);
            text.setLeft(text.left() + metrics.horizontalAdvance(reply) +
                         this->margin_);
        }

        painter->setPen(textColor);
        painter->drawText(
            text, align,
            metrics.elidedText(this->text_, Qt::ElideRight, text.width()));
        painter->restore();
    }

    QSize sizeHint(const QRect &rect) const override
    {
        return {rect.width(), this->height_};
    }

private:
    QString text_;
    QString reply_;
    QString age_;
    int height_;
    int margin_;
    std::function<void()> action_;
};

}  // namespace

StashPopup::StashPopup(QWidget *input, QWidget *toggle)
    : BasePopup({BaseWindow::Frameless, BaseWindow::DontFocus,
                 BaseWindow::DisableLayoutSave},
                input)
    , input_(input)
    , toggle_(toggle)
    , model_(this)
{
    this->initLayout();
    this->themeChangedEvent();
}

void StashPopup::initLayout()
{
    LayoutCreator<QWidget> creator(this->getLayoutContainer());
    auto vbox = creator.setLayoutType<QVBoxLayout>();
    // Leaves space for the border
    vbox->setContentsMargins(1, 1, 1, 1);
    vbox->setSpacing(0);

    vbox.emplace<QLabel>("Stashed messages").assign(&this->ui_.title);

    auto list = vbox.emplace<GenericListView>().assign(&this->ui_.list);
    list->setModel(&this->model_);
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setFocusPolicy(Qt::NoFocus);
    list->setMouseTracking(true);
    QObject::connect(this->ui_.list, &GenericListView::closeRequested, this,
                     &QWidget::hide);

    auto hint = vbox.emplace<QLabel>().assign(&this->ui_.hint);
    hint->setWordWrap(true);
}

int StashPopup::rowHeight() const
{
    return int(ROW_HEIGHT * this->scale());
}

void StashPopup::showStash(const Stash &stash, const QString &stashKey)
{
    const auto oldRow = this->isVisible() ? this->selectedRow() : 0;
    const auto count = int(stash.size());
    this->stash_ = stash;

    const auto margin = int(MARGIN * this->scale());
    this->model_.clear();
    for (int row = 0; row < count; ++row)
    {
        this->model_.addItem(std::make_unique<StashItem>(
            stash[size_t(row)], this->rowHeight(), margin, [this, row] {
                this->restoreRow(row);
            }));
    }

    const auto font =
        getApp()->getFonts()->getFont(FontStyle::UiMedium, this->scale());
    for (auto *label : {this->ui_.title, this->ui_.hint})
    {
        label->setFont(font);
        label->setContentsMargins(margin, margin / 2, margin, margin / 2);
    }
    this->ui_.list->setFont(font);

    if (count > 0)
    {
        this->ui_.hint->setText(
            u"Enter: put back   Delete: remove   Esc: close"_s);
    }
    else if (stashKey.isEmpty())
    {
        this->ui_.hint->setText(u"Nothing is stashed in this split."_s);
    }
    else
    {
        this->ui_.hint->setText(
            u"Nothing is stashed in this split. %1 stashes what you typed."_s
                .arg(stashKey));
    }

    this->ui_.list->setVisible(count > 0);
    this->ui_.list->setFixedHeight(std::min(count, MAX_VISIBLE_ROWS) *
                                   this->rowHeight());

    this->place();
    this->show();
    this->raise();

    if (count > 0)
    {
        const auto index = this->model_.index(std::clamp(oldRow, 0, count - 1));
        this->ui_.list->setCurrentIndex(index);
        this->ui_.list->scrollTo(index);
    }
}

void StashPopup::place()
{
    if (!this->input_)
    {
        return;
    }

    const auto width = this->input_->width();
    auto *layout = this->getLayoutContainer()->layout();
    layout->invalidate();
    const auto height = layout->hasHeightForWidth()
                            ? layout->totalHeightForWidth(width)
                            : layout->totalSizeHint().height();
    this->setFixedSize(width, height);
    this->move(this->input_->mapToGlobal(QPoint{0, 0}) - QPoint{0, height});
}

int StashPopup::selectedRow() const
{
    return this->ui_.list->currentIndex().row();
}

void StashPopup::restoreRow(int row)
{
    this->hide();
    this->restoreRequested(row);
}

bool StashPopup::handlesKey(const QKeyEvent &event)
{
    if ((event.modifiers() & ~Qt::KeypadModifier) != Qt::NoModifier)
    {
        return false;
    }
    switch (event.key())
    {
        case Qt::Key_Up:
        case Qt::Key_Down:
        case Qt::Key_Return:
        case Qt::Key_Enter:
        case Qt::Key_Escape:
        case Qt::Key_Delete:
            return true;
        default:
            return false;
    }
}

bool StashPopup::handleKey(const QKeyEvent &event)
{
    if (!StashPopup::handlesKey(event))
    {
        return false;
    }

    const auto row = this->selectedRow();
    const auto count = this->model_.rowCount();
    switch (event.key())
    {
        case Qt::Key_Escape:
            this->hide();
            break;
        case Qt::Key_Up:
        case Qt::Key_Down:
            if (count > 0)
            {
                const auto step = event.key() == Qt::Key_Down ? 1 : count - 1;
                this->ui_.list->setCurrentIndex(
                    this->model_.index((row + step) % count));
            }
            break;
        case Qt::Key_Delete:
            if (row >= 0)
            {
                this->deleteRequested(row);
            }
            break;
        default:
            if (row >= 0)
            {
                this->restoreRow(row);
            }
            else
            {
                this->hide();
            }
            break;
    }
    return true;
}

bool StashPopup::listEvent(QEvent *event)
{
    switch (event->type())
    {
        case QEvent::MouseMove: {
            const auto index = this->ui_.list->indexAt(
                static_cast<QMouseEvent *>(event)->pos());
            if (index.isValid())
            {
                this->ui_.list->setCurrentIndex(index);
            }
            return false;
        }
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonDblClick:
        case QEvent::MouseButtonRelease: {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            const auto index = this->ui_.list->indexAt(mouse->pos());
            if (!index.isValid() || mouse->button() != Qt::LeftButton)
            {
                return true;
            }
            if (!deleteRect(this->ui_.list->visualRect(index))
                     .contains(mouse->pos()))
            {
                return false;
            }
            if (event->type() != QEvent::MouseButtonRelease)
            {
                this->deleteRequested(index.row());
            }
            return true;
        }
        case QEvent::ToolTip: {
            const auto *help = static_cast<QHelpEvent *>(event);
            const auto index = this->ui_.list->indexAt(help->pos());
            if (index.isValid())
            {
                QToolTip::showText(
                    help->globalPos(),
                    u"<p>"_s +
                        this->stash_[size_t(index.row())].text.toHtmlEscaped() +
                        u"</p>"_s,
                    this->ui_.list->viewport());
            }
            return true;
        }
        default:
            return false;
    }
}

bool StashPopup::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == this->ui_.list->viewport())
    {
        return this->listEvent(event);
    }

    // The popup doesn't get the focus, so it can't lose it either
    switch (event->type())
    {
        case QEvent::MouseButtonPress: {
            auto *widget = qobject_cast<QWidget *>(watched);
            const auto isIn = [widget](const QWidget *parent) {
                return parent != nullptr &&
                       (widget == parent || parent->isAncestorOf(widget));
            };
            if (widget != nullptr && !isIn(this) && !isIn(this->toggle_))
            {
                this->hide();
            }
            break;
        }
        case QEvent::Move:
        case QEvent::Resize:
            if (this->input_ &&
                (watched == this->input_ || watched == this->input_->window()))
            {
                // The input is laid out after its window got the event
                QTimer::singleShot(0, this, &StashPopup::place);
            }
            break;
        case QEvent::Hide:
        case QEvent::WindowDeactivate:
            if (this->input_ &&
                (watched == this->input_ || watched == this->input_->window()))
            {
                this->hide();
            }
            break;
        default:
            break;
    }
    return false;
}

void StashPopup::showEvent(QShowEvent *event)
{
    BasePopup::showEvent(event);
    // Calling this again only moves the filter to the front
    qApp->installEventFilter(this);
}

void StashPopup::hideEvent(QHideEvent *event)
{
    qApp->removeEventFilter(this);
    BasePopup::hideEvent(event);
}

void StashPopup::paintEvent(QPaintEvent * /*event*/)
{
    QPainter painter(this);
    painter.fillRect(this->rect(), this->theme->splits.input.background);
    painter.setPen(this->theme->isLightTheme() ? QColor(0xbbbbbb)
                                               : QColor(0x484848));
    painter.drawRect(this->rect().adjusted(0, 0, -1, -1));
}

void StashPopup::themeChangedEvent()
{
    BasePopup::themeChangedEvent();

    this->ui_.list->refreshTheme(*this->theme);
    auto dim = this->theme->window.text;
    dim.setAlphaF(0.6F);
    for (auto *label : {this->ui_.title, this->ui_.hint})
    {
        label->setStyleSheet(u"color: %1"_s.arg(dim.name(QColor::HexArgb)));
    }
}

}  // namespace chatterino
