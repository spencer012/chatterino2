// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "widgets/DraggablePopup.hpp"

#include <pajlada/signals/signalholder.hpp>
#include <QPointer>

#include <memory>

namespace chatterino {

class ChannelView;
class EditUserNotesDialog;
class Label;
class MarkdownLabel;
class PixmapButton;
class Split;
class YouTubeChannel;

/// The usercard for YouTube: who someone is and what they wrote in this chat
class YouTubeUserPopup final : public DraggablePopup
{
public:
    /// @param login see youtube::Author::login
    static void showAtCursor(const QString &login,
                             const std::shared_ptr<YouTubeChannel> &channel,
                             Split *split);

    YouTubeUserPopup(QString login, std::shared_ptr<YouTubeChannel> channel,
                     Split *split);

protected:
    void windowDeactivationEvent() override;

private:
    void initLayout();
    void addShortcuts() override;

    void showMessages();
    void updateNotes();
    void editNotes();
    void loadAvatar(const QString &url);
    void openInBrowser() const;

    const QString login_;
    const std::shared_ptr<YouTubeChannel> channel_;
    Split *split_;
    const bool closeAutomatically_;

    /// Empty if they haven't chatted (e.g. for mentions of someone else)
    QString userID_;
    QString displayName_;

    struct {
        PixmapButton *avatar = nullptr;
        MarkdownLabel *notes = nullptr;
        Label *noMessages = nullptr;
        ChannelView *messages = nullptr;
    } ui_;

    QPointer<EditUserNotesDialog> notesDialog_;
    pajlada::Signals::SignalHolder signalHolder_;
};

}  // namespace chatterino
