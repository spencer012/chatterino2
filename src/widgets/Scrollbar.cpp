// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/Scrollbar.hpp"

#include "common/QLogging.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "singletons/WindowManager.hpp"
#include "widgets/helper/ChannelView.hpp"

#include <QMouseEvent>
#include <QPainter>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <iterator>

namespace {

constexpr int MIN_THUMB_HEIGHT = 10;

/// Amount of messages to move by when clicking on the track
constexpr qreal SCROLL_DELTA = 5.0;

bool areClose(auto a, auto b)
{
    return std::abs(a - b) <= 0.0001;
}

}  // namespace

namespace chatterino {

Scrollbar::Scrollbar(size_t messagesLimit, ChannelView *parent)
    : BaseWidget(parent)
    , currentValueAnimation_(this, "currentValue_")
    , highlights_(std::max<size_t>(1, messagesLimit))
{
    this->resize(static_cast<int>(16 * this->scale()), 100);
    this->currentValueAnimation_.setDuration(150);
    this->currentValueAnimation_.setEasingCurve(
        QEasingCurve(QEasingCurve::OutCubic));
    connect(&this->currentValueAnimation_, &QAbstractAnimation::finished, this,
            &Scrollbar::resetBounds);

    this->setMouseTracking(true);

    getSettings()->hideScrollbarThumb.connect(
        [this](bool newValue) {
            this->settingHideThumb = newValue;
            this->update();
        },
        this->signalHolder);

    getSettings()->hideScrollbarHighlights.connect(
        [this](bool newValue) {
            this->settingHideHighlights = newValue;
            this->update();
        },
        this->signalHolder);

    getSettings()->lastMessageColor.connect(
        [this](const QString &newValue) {
            this->lastMessageMarkerColor_ =
                newValue.isEmpty() ? QColor() : QColor(newValue);
            this->update();
        },
        this->signalHolder);
}

boost::circular_buffer<ScrollbarHighlight> Scrollbar::getHighlights() const
{
    return this->highlights_;
}

void Scrollbar::addHighlight(ScrollbarHighlight highlight)
{
    if (this->highlights_.full())
    {
        this->highlightMarkers_.erase(this->highlightOffset_++);
    }
    if (highlight.isNull())
    {
        // In a long history, this moves the markers by a fraction of a pixel.
        // That's not worth drawing thousands of them for every message.
        constexpr qreal MAX_OFFSET = 0.25;
        this->highlightLayerOffset_ +=
            static_cast<qreal>(this->height()) /
            static_cast<qreal>(this->highlights_.size() + 1);
        this->highlightLayerDirty_ |= this->highlightLayerOffset_ > MAX_OFFSET;
    }
    else
    {
        this->highlightLayerDirty_ = true;
        this->highlightMarkers_.emplace(
            this->highlightOffset_ + static_cast<int64_t>(std::min(
                                         this->highlights_.size(),
                                         this->highlights_.capacity() - 1)),
            highlight);
    }
    this->highlights_.push_back(std::move(highlight));
}

void Scrollbar::addHighlightsAtStart(
    const std::vector<ScrollbarHighlight> &highlights)
{
    size_t nItems = std::min(highlights.size(), this->highlights_.capacity() -
                                                    this->highlights_.size());

    if (nItems == 0)
    {
        return;
    }

    for (size_t i = 0; i < nItems; i++)
    {
        const auto &highlight = highlights[highlights.size() - 1 - i];
        this->highlights_.push_front(highlight);
        --this->highlightOffset_;
        if (!highlight.isNull())
        {
            this->highlightMarkers_.emplace(this->highlightOffset_, highlight);
        }
    }
    this->highlightLayerDirty_ = true;
}

void Scrollbar::replaceHighlight(size_t index, ScrollbarHighlight replacement)
{
    if (this->highlights_.size() <= index)
    {
        return;
    }

    this->highlights_[index] = std::move(replacement);
    const auto key = this->highlightOffset_ + static_cast<int64_t>(index);
    if (this->highlights_[index].isNull())
    {
        this->highlightMarkers_.erase(key);
    }
    else
    {
        this->highlightMarkers_.insert_or_assign(key, this->highlights_[index]);
    }
    this->highlightLayerDirty_ = true;
}

void Scrollbar::setHighlights(std::vector<ScrollbarHighlight> &&highlights)
{
    const auto count =
        std::min(highlights.size(), this->highlights_.capacity());
    this->highlights_.assign(this->highlights_.capacity(),
                             std::make_move_iterator(highlights.end() - count),
                             std::make_move_iterator(highlights.end()));
    this->rebuildHighlightMarkers();
}

void Scrollbar::replaceHighlightsTail(
    size_t removedFromStart, size_t keep,
    const std::vector<ScrollbarHighlight> &tail)
{
    removedFromStart = std::min(removedFromStart, this->highlights_.size());
    this->highlights_.erase_begin(removedFromStart);
    this->highlightOffset_ += static_cast<int64_t>(removedFromStart);
    this->highlightMarkers_.erase(
        this->highlightMarkers_.begin(),
        this->highlightMarkers_.lower_bound(this->highlightOffset_));

    keep = std::min(keep, this->highlights_.size());
    this->highlights_.erase_end(this->highlights_.size() - keep);
    this->highlightMarkers_.erase(
        this->highlightMarkers_.lower_bound(this->highlightOffset_ +
                                            static_cast<int64_t>(keep)),
        this->highlightMarkers_.end());

    for (const auto &highlight : tail)
    {
        this->addHighlight(highlight);
    }
    this->highlightLayerDirty_ = true;
}

void Scrollbar::clearHighlights()
{
    this->highlights_.clear();
    this->highlightMarkers_.clear();
    this->highlightOffset_ = 0;
    this->highlightLayerDirty_ = true;
}

void Scrollbar::rebuildHighlightMarkers()
{
    this->highlightMarkers_.clear();
    this->highlightOffset_ = 0;
    for (size_t i = 0; i < this->highlights_.size(); ++i)
    {
        if (!this->highlights_[i].isNull())
        {
            this->highlightMarkers_.emplace(static_cast<int64_t>(i),
                                            this->highlights_[i]);
        }
    }
    this->highlightLayerDirty_ = true;
}

void Scrollbar::setMessageLimit(size_t limit)
{
    limit = std::max<size_t>(1, limit);
    while (this->highlights_.size() > limit)
    {
        this->highlights_.pop_front();
    }
    this->highlights_.set_capacity(limit);
    this->rebuildHighlightMarkers();
}

void Scrollbar::themeChangedEvent()
{
    BaseWidget::themeChangedEvent();
    this->highlightLayerDirty_ = true;
}

void Scrollbar::setLastMessageMarker(std::optional<qreal> relativePosition)
{
    if (this->lastMessageMarkerRelativePosition_ == relativePosition)
    {
        return;
    }

    this->lastMessageMarkerRelativePosition_ = relativePosition;
    this->update();
}

void Scrollbar::scrollToBottom(bool animate)
{
    this->setDesiredValue(this->getBottom(), animate);
}

void Scrollbar::scrollToTop(bool animate)
{
    this->setDesiredValue(this->minimum_, animate);
}

bool Scrollbar::isAtBottom() const
{
    return this->atBottom_;
}

void Scrollbar::setMaximum(qreal value)
{
    this->maximum_ = value;

    this->updateScroll();
}

void Scrollbar::offsetMaximum(qreal value)
{
    this->maximum_ += value;

    this->updateScroll();
}

void Scrollbar::resetBounds()
{
    if (this->minimum_ > 0)
    {
        this->maximum_ -= this->minimum_;
        this->desiredValue_ -= this->minimum_;
        this->currentValue_ -= this->minimum_;
        this->minimum_ = 0;
    }
}

void Scrollbar::setMinimum(qreal value)
{
    this->minimum_ = value;

    this->updateScroll();
}

void Scrollbar::offsetMinimum(qreal value)
{
    this->minimum_ += value;

    if (this->minimum_ > this->desiredValue_)
    {
        this->scrollToTop();
    }

    this->updateScroll();
}

void Scrollbar::setPageSize(qreal value)
{
    this->pageSize_ = value;

    this->updateScroll();
}

void Scrollbar::setDesiredValue(qreal value, bool animated)
{
    // this can't use std::clamp, because minimum_ < getBottom() isn't always
    // true, which is a precondition for std::clamp
    value = std::max(this->minimum_, std::min(this->getBottom(), value));
    if (areClose(this->currentValue_, value))
    {
        // value has not changed
        return;
    }

    this->desiredValue_ = value;

    this->desiredValueChanged_.invoke();

    this->atBottom_ = areClose(this->getBottom(), value);

    if (animated && getSettings()->enableSmoothScrolling)
    {
        // stop() does not emit QAbstractAnimation::finished().
        this->currentValueAnimation_.stop();
        this->currentValueAnimation_.setStartValue(this->currentValue_);
        this->currentValueAnimation_.setEndValue(value);
        this->currentValueAnimation_.start();
    }
    else
    {
        if (this->currentValueAnimation_.state() != QPropertyAnimation::Stopped)
        {
            this->currentValueAnimation_.setEndValue(value);
        }
        else
        {
            this->setCurrentValue(value);
            this->resetBounds();
        }
    }
}

qreal Scrollbar::getMaximum() const
{
    return this->maximum_;
}

qreal Scrollbar::getMinimum() const
{
    return this->minimum_;
}

qreal Scrollbar::getPageSize() const
{
    return this->pageSize_;
}

qreal Scrollbar::getBottom() const
{
    return this->maximum_ - this->pageSize_;
}

qreal Scrollbar::getDesiredValue() const
{
    return this->desiredValue_;
}

qreal Scrollbar::getCurrentValue() const
{
    return this->currentValue_;
}

qreal Scrollbar::getRelativeCurrentValue() const
{
    // currentValue - minimum can be negative if minimum is incremented while
    // scrolling up to or down from the top when smooth scrolling is enabled.
    return std::clamp(this->currentValue_ - this->minimum_, 0.0,
                      this->currentValue_);
}

void Scrollbar::offset(qreal value)
{
    this->setDesiredValue(this->desiredValue_ + value);
}

pajlada::Signals::NoArgSignal &Scrollbar::getCurrentValueChanged()
{
    return this->currentValueChanged_;
}

pajlada::Signals::NoArgSignal &Scrollbar::getDesiredValueChanged()
{
    return this->desiredValueChanged_;
}

void Scrollbar::setCurrentValue(qreal value)
{
    value = std::max(this->minimum_, std::min(this->getBottom(), value));
    if (areClose(this->currentValue_, value))
    {
        // value has not changed
        return;
    }

    this->currentValue_ = value;

    this->updateScroll();
    this->currentValueChanged_.invoke();
}

void Scrollbar::printCurrentState(const QString &prefix) const
{
    qCDebug(chatterinoWidget).nospace().noquote()
        << prefix                                          //
        << " { currentValue: " << this->getCurrentValue()  //
        << ", desiredValue: " << this->getDesiredValue()   //
        << ", maximum: " << this->getMaximum()             //
        << ", minimum: " << this->getMinimum()             //
        << ", pageSize: " << this->getPageSize()           //
        << " }";
}

void Scrollbar::paintEvent(QPaintEvent * /*event*/)
{
    bool mouseOver = this->mouseOverLocation_ != MouseLocation::Outside;
    int xOffset =
        mouseOver ? 0 : this->width() - static_cast<int>(4.0F * this->scale());

    QPainter painter(this);
    painter.fillRect(this->rect(), this->theme->scrollbars.background);

    if (this->shouldShowThumb())
    {
        this->thumbRect_.setX(xOffset);

        // mouse over thumb
        if (this->mouseDownLocation_ == MouseLocation::InsideThumb)
        {
            painter.fillRect(this->thumbRect_,
                             this->theme->scrollbars.thumbSelected);
        }
        // mouse not over thumb
        else
        {
            painter.fillRect(this->thumbRect_, this->theme->scrollbars.thumb);
        }
    }

    if (this->shouldShowHighlights())
    {
        this->paintHighlights(painter);
    }

    if (this->lastMessageMarkerRelativePosition_.has_value() &&
        this->lastMessageMarkerColor_.isValid())
    {
        const auto range = this->maximum_ - this->minimum_;

        if (range > 0 && *this->lastMessageMarkerRelativePosition_ >= 0 &&
            *this->lastMessageMarkerRelativePosition_ <= range)
        {
            const auto relativePosition =
                *this->lastMessageMarkerRelativePosition_ / range;

            const auto y = std::clamp(static_cast<int>(std::lround(
                                          relativePosition * this->height())),
                                      0, std::max(0, this->height() - 1));

            QColor color = this->lastMessageMarkerColor_;
            color.setAlpha(255);

            painter.fillRect(0, y, this->width(), 1, color);
        }
    }
}

void Scrollbar::paintHighlights(QPainter &painter)
{
    if (this->highlightMarkers_.empty())
    {
        return;
    }
    const auto ratio = this->devicePixelRatioF();
    const QSize pixels(qRound(this->width() * ratio),
                       qRound(this->height() * ratio));
    if (this->highlightLayerDirty_ || this->highlightLayer_.size() != pixels ||
        this->highlightLayer_.devicePixelRatioF() != ratio)
    {
        this->highlightLayer_ = QPixmap(pixels);
        this->highlightLayer_.setDevicePixelRatio(ratio);
        this->highlightLayer_.fill(Qt::transparent);
        QPainter layerPainter(&this->highlightLayer_);
        const auto dY = static_cast<float>(this->height()) /
                        static_cast<float>(this->highlights_.size());
        const auto highlightHeight =
            static_cast<int>(std::ceil(std::max(this->scale() * 2.0F, dY)));
        const auto w = this->width();
        const auto positionOf = [&](int64_t sequence) {
            return static_cast<int>(
                dY * static_cast<float>(sequence - this->highlightOffset_));
        };
        for (auto it = this->highlightMarkers_.begin();
             it != this->highlightMarkers_.end(); ++it)
        {
            const auto &highlight = it->second;
            const auto y = positionOf(it->first);
            // In a long history, there are many markers for each pixel. The
            // next one covers this one if it's drawn at the same position.
            const auto next = std::next(it);
            if (next != this->highlightMarkers_.end() &&
                next->second.getStyle() == highlight.getStyle() &&
                positionOf(next->first) == y)
            {
                continue;
            }
            auto color = highlight.getColor();
            color.setAlpha(255);
            switch (highlight.getStyle())
            {
                case ScrollbarHighlight::Style::Default:
                    layerPainter.fillRect(w / 8 * 3, y, w / 4, highlightHeight,
                                          color);
                    break;
                case ScrollbarHighlight::Style::Line:
                    layerPainter.fillRect(0, y, w, 1, color);
                    break;
                case ScrollbarHighlight::Style::None:
                    break;
            }
        }
        this->highlightLayerDirty_ = false;
        this->highlightLayerOffset_ = 0;
    }
    painter.drawPixmap(0, 0, this->highlightLayer_);
}

void Scrollbar::resizeEvent(QResizeEvent * /*event*/)
{
    this->resize(static_cast<int>(16 * this->scale()), this->height());
}

void Scrollbar::mouseMoveEvent(QMouseEvent *event)
{
    if (!this->shouldHandleMouseEvents())
    {
        return;
    }

    if (this->mouseDownLocation_ == MouseLocation::Outside)
    {
        auto moveLocation = this->locationOfMouseEvent(event);
        if (this->mouseOverLocation_ != moveLocation)
        {
            this->mouseOverLocation_ = moveLocation;
            this->update();
        }
    }
    else if (this->mouseDownLocation_ == MouseLocation::InsideThumb)
    {
        qreal delta =
            static_cast<qreal>(event->pos().y() - this->lastMousePosition_.y());

        this->setDesiredValue(
            this->desiredValue_ +
            (delta / std::max<qreal>(0.00000002, this->trackHeight_)) *
                this->maximum_);
    }

    this->lastMousePosition_ = event->pos();
}

void Scrollbar::mousePressEvent(QMouseEvent *event)
{
    if (!this->shouldHandleMouseEvents())
    {
        return;
    }

    this->mouseDownLocation_ = this->locationOfMouseEvent(event);
    this->update();
}

void Scrollbar::mouseReleaseEvent(QMouseEvent *event)
{
    if (!this->shouldHandleMouseEvents())
    {
        return;
    }

    auto releaseLocation = this->locationOfMouseEvent(event);
    if (this->mouseDownLocation_ != releaseLocation)
    {
        // Ignore event. User released the mouse from a different spot than
        // they first clicked. For example, they clicked above the thumb,
        // changed their mind, dragged the mouse below the thumb, and released.
        this->mouseDownLocation_ = MouseLocation::Outside;
        return;
    }

    switch (releaseLocation)
    {
        case MouseLocation::AboveThumb:
            // Move scrollbar up a small bit.
            this->setDesiredValue(this->desiredValue_ - SCROLL_DELTA, true);
            break;
        case MouseLocation::BelowThumb:
            // Move scrollbar down a small bit.
            this->setDesiredValue(this->desiredValue_ + SCROLL_DELTA, true);
            break;
        default:
            break;
    }

    this->mouseDownLocation_ = MouseLocation::Outside;
    this->update();
}

void Scrollbar::leaveEvent(QEvent * /*event*/)
{
    this->mouseOverLocation_ = MouseLocation::Outside;
    this->update();
}

void Scrollbar::updateScroll()
{
    this->trackHeight_ = this->height() - MIN_THUMB_HEIGHT - 1;

    auto nMessages = std::max<qreal>(1.0, this->maximum_ - this->minimum_);

    this->thumbRect_ = QRect{
        0,
        static_cast<int>((this->getRelativeCurrentValue()) / nMessages *
                         this->trackHeight_) +
            1,
        this->width(),
        static_cast<int>(this->pageSize_ / nMessages * this->trackHeight_) +
            MIN_THUMB_HEIGHT,
    };

    this->update();
}

void Scrollbar::setHideThumb(bool hideThumb)
{
    if (this->hideThumb == hideThumb)
    {
        return;
    }

    this->hideThumb = hideThumb;
    this->update();
}

bool Scrollbar::shouldShowThumb() const
{
    return !(this->hideThumb || this->settingHideThumb);
}

void Scrollbar::setHideHighlights(bool hideHighlights)
{
    if (this->hideHighlights == hideHighlights)
    {
        return;
    }

    this->hideHighlights = hideHighlights;
    this->update();
}

bool Scrollbar::shouldShowHighlights() const
{
    return !(this->hideHighlights || this->settingHideHighlights);
}

bool Scrollbar::shouldHandleMouseEvents() const
{
    return this->shouldShowThumb();
}

Scrollbar::MouseLocation Scrollbar::locationOfMouseEvent(
    QMouseEvent *event) const
{
    int y = event->pos().y();

    if (y < this->thumbRect_.y())
    {
        return MouseLocation::AboveThumb;
    }

    if (this->thumbRect_.contains(2, y))
    {
        return MouseLocation::InsideThumb;
    }

    return MouseLocation::BelowThumb;
}

}  // namespace chatterino
