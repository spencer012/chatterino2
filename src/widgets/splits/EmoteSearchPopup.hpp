// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "controllers/emotesearch/EmoteSearch.hpp"
#include "widgets/BasePopup.hpp"
#include "widgets/listview/GenericListModel.hpp"

#include <QPointer>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <memory>
#include <vector>

class QLabel;
class QLineEdit;

namespace chatterino {

class Channel;
using ChannelPtr = std::shared_ptr<Channel>;
class GenericListView;

/// Finds an emote by a description of what it looks like (or by its name) and
/// inserts it into the input it was opened from.
class EmoteSearchPopup : public BasePopup
{
    Q_OBJECT

public:
    /// `keepOpen` is true if the popup should keep the focus, so that more
    /// emotes can be picked
    using Insert = std::function<void(const QString &name, bool keepOpen)>;

    EmoteSearchPopup(emotesearch::EmoteSearch &search,
                     const ChannelPtr &channel, Insert insert,
                     QWidget *parent);
    ~EmoteSearchPopup() override;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void themeChangedEvent() override;

private:
    void initLayout();
    void onPicked(const QString &name);
    void onTextChanged();
    void startSearch();
    void onResults(const emotesearch::Results &results);
    void onIndexChanged();
    /// Fills the list with the name matches and what the search found
    void updateList();
    void updateStatus();
    void selectRow(int row);

    /// Gone before the windows when Chatterino quits
    QPointer<emotesearch::EmoteSearch> search_;
    emotesearch::Pool pool_;
    QStringList names_;
    Insert insert_;

    struct {
        QLineEdit *input{};
        GenericListView *list{};
        QLabel *status{};
    } ui_;
    GenericListModel model_;

    QTimer searchTimer_;
    QTimer redrawTimer_;
    QTimer indexTimer_;

    /// What the list shows
    std::vector<size_t> shown_;
    emotesearch::Results results_;
    /// The query `results_` belongs to
    QString searchedQuery_;
    bool searching_ = false;
    /// The user picked a row, so it has to survive new results
    bool selectionMoved_ = false;
    /// The list asks to close after every pick, this one shouldn't
    bool keepOpen_ = false;
    /// Emotes in the index at the last search
    size_t searchedCount_ = 0;
};

}  // namespace chatterino
