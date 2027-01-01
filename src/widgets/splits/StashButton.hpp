// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "widgets/buttons/Button.hpp"

#include <QVariantAnimation>

namespace chatterino {

/// Shows how many messages are stashed in a split. Hidden if there are none.
class StashButton : public Button
{
    Q_OBJECT

public:
    explicit StashButton(BaseWidget *parent = nullptr);

    void setCount(size_t count);
    [[nodiscard]] size_t count() const;

    /// Lights up once, to show where the message went
    void pulse();

protected:
    void paintContent(QPainter &painter) override;
    void scaleChangedEvent(float scale) override;
    void themeChangedEvent() override;

private:
    void updateSize();
    QFont countFont() const;

    size_t count_ = 0;
    QVariantAnimation pulse_;
};

}  // namespace chatterino
