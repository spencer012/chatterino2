// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "common/StashedMessage.hpp"
#include "widgets/BasePopup.hpp"
#include "widgets/listview/GenericListModel.hpp"

#include <QPointer>

class QKeyEvent;
class QLabel;

namespace chatterino {

class GenericListView;

/// Lists the stashed messages of a split, above its input.
///
/// It never has the focus. The input passes on the keys.
class StashPopup : public BasePopup
{
    Q_OBJECT

public:
    /// @param input The widget the popup is shown above
    /// @param toggle Clicking this widget doesn't close the popup
    StashPopup(QWidget *input, QWidget *toggle);

    /// @param stashKey The shortcut that stashes, shown if nothing is stashed
    void showStash(const Stash &stash, const QString &stashKey);

    /// Whether handleKey does something for this key
    static bool handlesKey(const QKeyEvent &event);
    /// Returns true if the key was handled
    bool handleKey(const QKeyEvent &event);

    [[nodiscard]] int selectedRow() const;

Q_SIGNALS:
    void restoreRequested(int row);
    void deleteRequested(int row);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void themeChangedEvent() override;

private:
    void initLayout();
    /// Sets the size and moves it above the input
    void place();
    bool listEvent(QEvent *event);
    void restoreRow(int row);
    int rowHeight() const;

    QPointer<QWidget> input_;
    QPointer<QWidget> toggle_;
    Stash stash_;

    struct {
        QLabel *title{};
        GenericListView *list{};
        QLabel *hint{};
    } ui_;
    GenericListModel model_;
};

}  // namespace chatterino
