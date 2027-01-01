// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/splits/EmoteSearchPopup.hpp"

#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "singletons/Theme.hpp"
#include "util/LayoutCreator.hpp"
#include "widgets/listview/GenericListItem.hpp"
#include "widgets/listview/GenericListView.hpp"

#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPainter>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace chatterino {

using namespace Qt::StringLiterals;
using namespace emotesearch;

namespace {

constexpr int SEARCH_DELAY_MS = 450;
constexpr int REDRAW_INTERVAL_MS = 33;
/// While emotes are being added, how often new ones get into the results
constexpr int INDEX_UPDATE_MS = 8'000;
constexpr int MIN_DESCRIPTION_LENGTH = 3;
constexpr int MAX_QUERY_LENGTH = 200;
constexpr size_t MAX_SHOWN = 40;
constexpr size_t MAX_NAMES_FIRST = 8;
constexpr int ROW_HEIGHT = 40;

class EmoteSearchItem : public GenericListItem
{
public:
    EmoteSearchItem(const Candidate &candidate,
                    std::function<void(const QString &)> action)
        : emote_(candidate.emote)
        , provider_(candidate.provider)
        , action_(std::move(action))
    {
    }

    void action() override
    {
        this->action_(this->emote_->getCopyString());
    }

    void paint(QPainter *painter, const QRect &rect) const override
    {
        constexpr int margin = 4;
        constexpr int height = ROW_HEIGHT - margin * 2;
        constexpr int maxWidth = height * 3;

        painter->save();
        painter->setRenderHint(QPainter::SmoothPixmapTransform);

        int left = rect.left() + margin;
        int width = height;
        const auto &image = this->emote_->images.getImage(2);
        if (image)
        {
            const auto pixmap = image->pixmapOrLoad();
            if (pixmap && !pixmap->isNull())
            {
                const auto size = pixmap->size().scaled(maxWidth, height,
                                                        Qt::KeepAspectRatio);
                width = std::max(width, size.width());
                painter->drawPixmap(
                    QRect(QPoint(left + (width - size.width()) / 2,
                                 rect.top() + (ROW_HEIGHT - size.height()) / 2),
                          size),
                    *pixmap);
            }
        }
        left += width + margin * 2;

        QRect text(left, rect.top(), rect.right() - left, rect.height());
        const auto &name = this->emote_->name.string;
        QRect used;
        painter->drawText(text, Qt::AlignLeft | Qt::AlignVCenter, name, &used);
        text.setLeft(used.right() + margin * 3);
        painter->setOpacity(0.6);
        painter->drawText(text, Qt::AlignLeft | Qt::AlignVCenter,
                          this->provider_);
        painter->restore();
    }

    QSize sizeHint(const QRect &rect) const override
    {
        return {rect.width(), ROW_HEIGHT};
    }

private:
    EmotePtr emote_;
    QString provider_;
    std::function<void(const QString &)> action_;
};

QString describes(EmbedBackend backend)
{
    switch (backend)
    {
        case EmbedBackend::Local:
            return u"local model"_s;
        case EmbedBackend::OpenRouter:
            return u"OpenRouter"_s;
        case EmbedBackend::None:
            break;
    }
    return {};
}

}  // namespace

EmoteSearchPopup::EmoteSearchPopup(EmoteSearch &search,
                                   const ChannelPtr &channel, Insert insert,
                                   QWidget *parent)
    : BasePopup(
          {
              BaseWindow::Frameless,
              BaseWindow::TopMost,
              BaseWindow::DisableLayoutSave,
              BaseWindow::BoundsCheckOnShow,
          },
          parent)
    , search_(&search)
    , pool_(collectEmotes(channel.get()))
    , insert_(std::move(insert))
    , model_(this)
{
    this->names_.reserve(qsizetype(this->pool_->size()));
    for (const auto &candidate : *this->pool_)
    {
        this->names_.append(candidate.emote->name.string);
    }

    this->windowDeactivateAction = WindowDeactivateAction::Delete;
    this->setAttribute(Qt::WA_DeleteOnClose);
    this->initLayout();
    this->themeChangedEvent();
    this->resize(420, 460);

    this->searchTimer_.setSingleShot(true);
    this->searchTimer_.setInterval(SEARCH_DELAY_MS);
    QObject::connect(&this->searchTimer_, &QTimer::timeout, this,
                     &EmoteSearchPopup::startSearch);

    // Animated emotes
    this->redrawTimer_.setInterval(REDRAW_INTERVAL_MS);
    QObject::connect(&this->redrawTimer_, &QTimer::timeout, this, [this] {
        this->ui_.list->viewport()->update();
    });
    this->redrawTimer_.start();

    this->indexTimer_.setSingleShot(true);
    this->indexTimer_.setInterval(INDEX_UPDATE_MS);
    QObject::connect(&this->indexTimer_, &QTimer::timeout, this, [this] {
        this->startSearch();
    });

    QObject::connect(&search, &EmoteSearch::indexChanged, this,
                     &EmoteSearchPopup::onIndexChanged);
    search.prepare();
    search.addMissing(this->pool_);
    this->updateStatus();
}

EmoteSearchPopup::~EmoteSearchPopup()
{
    if (this->search_)
    {
        this->search_->cancelSearch();
    }
}

void EmoteSearchPopup::initLayout()
{
    LayoutCreator<QWidget> creator(this->BaseWindow::getLayoutContainer());
    auto vbox = creator.setLayoutType<QVBoxLayout>();

    auto input = vbox.emplace<QLineEdit>().assign(&this->ui_.input);
    input->setPlaceholderText("What does the emote look like?");
    input->setMaxLength(MAX_QUERY_LENGTH);
    QObject::connect(this->ui_.input, &QLineEdit::textChanged, this,
                     &EmoteSearchPopup::onTextChanged);

    auto list = vbox.emplace<GenericListView>().assign(&this->ui_.list);
    list->setModel(&this->model_);
    list->setInvokeActionOnTab(true);
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setFocusPolicy(Qt::NoFocus);
    QObject::connect(this->ui_.list, &GenericListView::closeRequested, this,
                     [this] {
                         if (!std::exchange(this->keepOpen_, false))
                         {
                             this->close();
                         }
                     });

    auto status = vbox.emplace<QLabel>().assign(&this->ui_.status);
    status->setWordWrap(true);

    this->ui_.input->installEventFilter(this);
}

void EmoteSearchPopup::showEvent(QShowEvent *event)
{
    BasePopup::showEvent(event);
    this->ui_.input->setFocus();
}

void EmoteSearchPopup::themeChangedEvent()
{
    BasePopup::themeChangedEvent();

    this->ui_.input->setStyleSheet(this->theme->splits.input.styleSheet);
    this->ui_.list->refreshTheme(*this->theme);
}

bool EmoteSearchPopup::eventFilter(QObject *watched, QEvent *event)
{
    if (watched != this->ui_.input || event->type() != QEvent::KeyPress)
    {
        return BasePopup::eventFilter(watched, event);
    }

    const auto key = static_cast<QKeyEvent *>(event)->key();
    const bool accepts =
        key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Tab;
    if (accepts)
    {
        if (this->searchTimer_.isActive() &&
            (this->shown_.empty() ||
             matchNames(this->names_, this->ui_.input->text()).empty()))
        {
            // The list doesn't belong to this text, don't insert from it
            this->startSearch();
            return true;
        }
        if (!this->ui_.list->currentIndex().isValid())
        {
            return true;
        }
    }
    if (key == Qt::Key_Up || key == Qt::Key_Down)
    {
        this->selectionMoved_ = true;
    }
    return this->ui_.list->eventFilter(watched, event);
}

void EmoteSearchPopup::onPicked(const QString &name)
{
    this->keepOpen_ =
        QApplication::keyboardModifiers().testFlag(Qt::ShiftModifier);
    if (this->keepOpen_)
    {
        this->selectionMoved_ = true;
    }
    this->insert_(name, this->keepOpen_);
}

void EmoteSearchPopup::onTextChanged()
{
    const auto text = this->ui_.input->text().trimmed();
    this->search_->cancelSearch();
    this->searching_ = false;
    this->selectionMoved_ = false;
    this->indexTimer_.stop();

    const bool nameMatches = !matchNames(this->names_, text).empty();
    if (text.isEmpty() || nameMatches)
    {
        this->results_ = {};
        this->searchedQuery_.clear();
        this->updateList();
    }
    // Otherwise the last results stay until there are new ones

    if (text.size() >= MIN_DESCRIPTION_LENGTH)
    {
        this->searchTimer_.start();
    }
    else
    {
        this->searchTimer_.stop();
    }
    this->updateStatus();
}

void EmoteSearchPopup::startSearch()
{
    this->searchTimer_.stop();
    this->indexTimer_.stop();
    const auto query = this->ui_.input->text().simplified();
    if (query.size() < MIN_DESCRIPTION_LENGTH)
    {
        return;
    }

    this->searchedCount_ = this->search_->countIndexed(this->pool_);
    this->searching_ = true;
    this->updateStatus();
    this->search_->search(query, this->pool_,
                          [weak = QPointer(this), query](const Results &r) {
                              if (auto *self = weak.data())
                              {
                                  self->searchedQuery_ = query;
                                  self->onResults(r);
                              }
                          });
}

void EmoteSearchPopup::onResults(const Results &results)
{
    this->searching_ = results.more;
    this->results_ = results;
    this->updateList();
    this->updateStatus();
    this->onIndexChanged();
}

void EmoteSearchPopup::onIndexChanged()
{
    this->updateStatus();
    if (this->searchedQuery_.isEmpty() || this->searching_ ||
        this->searchTimer_.isActive() ||
        this->search_->countIndexed(this->pool_) == this->searchedCount_)
    {
        return;
    }
    if (!this->search_->isAdding())
    {
        this->startSearch();
    }
    else if (!this->indexTimer_.isActive())
    {
        this->indexTimer_.start();
    }
}

void EmoteSearchPopup::updateList()
{
    const auto oldRow = this->ui_.list->currentIndex().row();
    const auto selected = this->selectionMoved_ && oldRow >= 0 &&
                                  size_t(oldRow) < this->shown_.size()
                              ? std::optional(this->shown_[size_t(oldRow)])
                              : std::nullopt;

    auto next =
        mergeNameMatches(matchNames(this->names_, this->ui_.input->text()),
                         this->results_.order, MAX_NAMES_FIRST, MAX_SHOWN);
    if (next == this->shown_)
    {
        return;
    }
    this->shown_ = std::move(next);

    this->model_.clear();
    for (const auto i : this->shown_)
    {
        this->model_.addItem(std::make_unique<EmoteSearchItem>(
            (*this->pool_)[i], [this](const QString &name) {
                this->onPicked(name);
            }));
    }

    int row = 0;
    if (selected)
    {
        const auto it = std::ranges::find(this->shown_, *selected);
        if (it != this->shown_.end())
        {
            row = int(it - this->shown_.begin());
        }
    }
    this->selectRow(row);
}

void EmoteSearchPopup::selectRow(int row)
{
    if (row < this->model_.rowCount())
    {
        const auto index = this->model_.index(row);
        this->ui_.list->setCurrentIndex(index);
        this->ui_.list->scrollTo(index);
    }
}

void EmoteSearchPopup::updateStatus()
{
    const auto total = this->pool_->size();
    const auto indexed = this->search_->countIndexed(this->pool_);
    const QLocale locale;

    QStringList parts;
    if (this->searching_)
    {
        parts.append(this->results_.order.empty() ? u"Searching…"_s
                                                  : u"Refining…"_s);
    }
    else if (!this->results_.error.isEmpty())
    {
        parts.append(this->results_.error);
    }
    else if (!this->searchedQuery_.isEmpty())
    {
        parts.append(u"Searched with "_s + describes(this->results_.backend));
    }

    if (!this->search_->addingError().isEmpty())
    {
        parts.append(u"Adding emotes stopped: "_s +
                     this->search_->addingError());
    }
    if (indexed < total)
    {
        if (!this->search_->hasApiKey())
        {
            parts.append(
                u"Add an OpenRouter API key in Settings > External tools to "
                "find emotes by description. Names work without it"_s);
        }
        else
        {
            parts.append((this->search_->isAdding()
                              ? u"Learning new emotes: %1 of %2"_s
                              : u"Knows %1 of %2 emotes"_s)
                             .arg(locale.toString(qulonglong(indexed)),
                                  locale.toString(qulonglong(total))));
        }
    }
    else if (parts.isEmpty())
    {
        parts.append(u"%1 emotes"_s.arg(locale.toString(qulonglong(total))));
    }
    this->ui_.status->setText(parts.join(u" · "_s));
}

}  // namespace chatterino
