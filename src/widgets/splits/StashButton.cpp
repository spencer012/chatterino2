// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/splits/StashButton.hpp"

#include "Application.hpp"
#include "singletons/Fonts.hpp"
#include "singletons/Theme.hpp"

#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>

namespace chatterino {

namespace {

// All sizes are before scaling
constexpr int HEIGHT = 18;
constexpr int PADDING = 5;
constexpr int ICON_WIDTH = 8;
constexpr int ICON_HEIGHT = 11;
constexpr int SPACING = 4;
constexpr int PULSE_MS = 900;

}  // namespace

StashButton::StashButton(BaseWidget *parent)
    : Button(parent)
{
    this->pulse_.setDuration(PULSE_MS);
    this->pulse_.setStartValue(0.6);
    this->pulse_.setEndValue(0.0);
    QObject::connect(&this->pulse_, &QVariantAnimation::valueChanged, this,
                     [this] {
                         this->update();
                     });
    this->hide();
}

void StashButton::setCount(size_t count)
{
    this->count_ = count;
    this->updateSize();
    this->update();
}

size_t StashButton::count() const
{
    return this->count_;
}

void StashButton::pulse()
{
    this->pulse_.stop();
    this->pulse_.start();
}

QFont StashButton::countFont() const
{
    return getApp()->getFonts()->getFont(FontStyle::UiMediumBold,
                                         this->scale());
}

void StashButton::updateSize()
{
    const auto textWidth =
        QFontMetrics(this->countFont())
            .horizontalAdvance(QString::number(this->count_));
    this->setFixedSize(
        int((PADDING * 2 + ICON_WIDTH + SPACING) * this->scale()) + textWidth,
        int(HEIGHT * this->scale()));
}

void StashButton::scaleChangedEvent(float scale)
{
    Button::scaleChangedEvent(scale);
    this->updateSize();
}

void StashButton::themeChangedEvent()
{
    Button::themeChangedEvent();
    this->update();
}

void StashButton::paintContent(QPainter &painter)
{
    const qreal scale = this->scale();

    if (this->pulse_.state() == QAbstractAnimation::Running)
    {
        auto color = this->theme->accent;
        color.setAlphaF(this->pulse_.currentValue().toFloat());
        painter.fillRect(this->rect(), color);
    }

    // A bookmark
    const qreal left = PADDING * scale;
    const qreal right = left + ICON_WIDTH * scale;
    const qreal top = (this->height() - ICON_HEIGHT * scale) / 2;
    const qreal bottom = top + ICON_HEIGHT * scale;
    QPainterPath path;
    path.moveTo(left, top);
    path.lineTo(right, top);
    path.lineTo(right, bottom);
    path.lineTo((left + right) / 2, bottom - 3 * scale);
    path.lineTo(left, bottom);
    path.closeSubpath();

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(this->theme->splits.input.text, 1.2 * scale);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.strokePath(path, pen);

    painter.setFont(this->countFont());
    painter.setPen(this->theme->accent);
    painter.drawText(
        QRectF(right + SPACING * scale, 0, this->width(), this->height()),
        Qt::AlignLeft | Qt::AlignVCenter, QString::number(this->count_));
    painter.restore();
}

}  // namespace chatterino
