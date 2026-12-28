#include "slideio/viewer/ui/AnnotationListPanel.h"

#include "slideio/viewer/app/AnnotationModel.h"
#include "slideio/viewer/ui/AnnotationListPolicy.h"
#include "slideio/viewer/ui/AnnotationShapeName.h"

#include <QAbstractItemView>
#include <QAction>
#include <QComboBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QScrollBar>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWidget>

namespace slideio::viewer::ui
{

namespace
{
constexpr int kIdRole = Qt::UserRole;
constexpr int kSyntheticRole = Qt::UserRole + 1;
// The tally is a separate view from the tree, so its role numbers are its own: this
// one is the same number as kIdRole, which means "the annotation id" on the tree only.
constexpr int kConfiguredRole = Qt::UserRole;

std::string rowTypeName(core::AnnotationType type)
{
    return shapeTypeName(type).toStdString();
}

/// The two columns a change of shape can alter.
void setShapeColumns(QTreeWidgetItem& item, const AnnotationRow& row)
{
    item.setText(0, QString::fromStdString(row.label));
    // The lock is said in words where the type is: nothing about this row
    // can change, and a greyed row would read as unavailable, not protected.
    item.setText(1, row.locked ? AnnotationListPanel::tr("%1 (locked)").arg(QString::fromStdString(row.type))
                               : QString::fromStdString(row.type));
}
}

struct AnnotationListPanel::Impl
{
    app::AnnotationModel* model = nullptr;
    QLineEdit* filter = nullptr;
    QComboBox* sort = nullptr;
    QTreeWidget* tree = nullptr;
    QComboBox* counting = nullptr;
    QTreeWidget* tally = nullptr;
    QLabel* hiddenNote = nullptr;
    std::vector<std::string> categories;

    /// The id applySelection last highlighted. The list scrolls to the selected
    /// row only when this changes, so a model change that leaves the selection
    /// alone does not yank the list back from wherever the user scrolled it.
    std::string lastScrolledId;
};

AnnotationListPanel::AnnotationListPanel(QWidget* parent)
    : QDockWidget(parent)
    , m_impl(std::make_unique<Impl>())
{
    setWindowTitle(QString::fromStdString(annotationDockTitle(0, 0)));

    auto* contents = new QWidget(this);
    auto* layout = new QVBoxLayout(contents);

    m_impl->filter = new QLineEdit(contents);
    m_impl->filter->setPlaceholderText(tr("Filter by label or classification"));
    m_impl->filter->setClearButtonEnabled(true);
    layout->addWidget(m_impl->filter);

    m_impl->counting = new QComboBox(contents);
    m_impl->counting->setEditable(true);
    m_impl->counting->setInsertPolicy(QComboBox::NoInsert);
    m_impl->counting->setToolTip(tr("New point markers are counted under this category"));
    m_impl->counting->addItem(tr("(none)"));
    // Both the combo and its line edit: an editable combo gives focus to the line
    // edit, which ignores the stepping keys so they propagate up to the combo.
    // Filtering at both ends means neither route reaches QComboBox::keyPressEvent.
    m_impl->counting->installEventFilter(this);
    if (QLineEdit* countingEdit = m_impl->counting->lineEdit(); countingEdit != nullptr) {
        countingEdit->installEventFilter(this);
    }

    m_impl->tally = new QTreeWidget(contents);
    m_impl->tally->setColumnCount(2);
    m_impl->tally->setHeaderHidden(true);
    m_impl->tally->setRootIsDecorated(false);
    m_impl->tally->setSelectionMode(QAbstractItemView::NoSelection);
    m_impl->tally->setFocusPolicy(Qt::NoFocus);
    m_impl->tally->header()->setStretchLastSection(false);
    m_impl->tally->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_impl->tally->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    // The strip must not grow at the list's expense as categories accumulate.
    m_impl->tally->setMaximumHeight(140);

    auto* countingRow = new QFormLayout;
    countingRow->addRow(tr("Counting:"), m_impl->counting);
    layout->insertLayout(0, countingRow);
    layout->insertWidget(1, m_impl->tally);

    // The tally counts every layer -- a clinical count never follows
    // visibility -- so it says when part of what it counts is hidden.
    m_impl->hiddenNote = new QLabel(contents);
    m_impl->hiddenNote->setVisible(false);
    layout->insertWidget(2, m_impl->hiddenNote);

    m_impl->sort = new QComboBox(contents);
    m_impl->sort->addItem(tr("Creation order"), static_cast<int>(AnnotationSortKey::CreationOrder));
    m_impl->sort->addItem(tr("Label"), static_cast<int>(AnnotationSortKey::Label));
    m_impl->sort->addItem(tr("Classification"), static_cast<int>(AnnotationSortKey::Classification));
    m_impl->sort->addItem(tr("Type"), static_cast<int>(AnnotationSortKey::Type));
    m_impl->sort->addItem(tr("Last modified"), static_cast<int>(AnnotationSortKey::ModifiedTime));
    layout->addWidget(m_impl->sort);

    m_impl->tree = new QTreeWidget(contents);
    m_impl->tree->setColumnCount(3);
    m_impl->tree->setHeaderLabels({tr("Label"), tr("Type"), tr("Classification")});
    m_impl->tree->setRootIsDecorated(false);
    m_impl->tree->setSelectionMode(QAbstractItemView::SingleSelection);
    // Right-click a row: Move to Layer (FR-ANN-20's layer assignment) and Fill
    // Holes. Move to Layer offers every layer but the one the annotation is on;
    // MainWindow checks locks and records the move as one undo step.
    m_impl->tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_impl->tree, &QWidget::customContextMenuRequested, this, [this](const QPoint& at) {
        const QTreeWidgetItem* item = m_impl->tree->itemAt(at);
        if (item == nullptr || m_impl->model == nullptr) {
            return;
        }
        const std::string id = item->data(0, kIdRole).toString().toStdString();
        const core::Annotation* annotation = m_impl->model->find(id);
        if (annotation == nullptr) {
            return;
        }
        m_impl->model->setSelected(id);
        const auto& layers = m_impl->model->layers();
        const std::string current = core::effectiveLayerId(*annotation, layers);
        QMenu menu(m_impl->tree);
        QMenu* moveMenu = menu.addMenu(tr("Move to Layer"));
        for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
            if (it->id == current) {
                continue;
            }
            QAction* action = moveMenu->addAction(QString::fromStdString(it->name));
            const std::string target = it->id;
            connect(action, &QAction::triggered, this, [this, id, target]() { emit moveToLayerRequested(id, target); });
        }
        // Disabled rather than absent for every other shape, so the user learns
        // that it exists.
        QAction* fillAction = menu.addAction(tr("Fill Holes"));
        fillAction->setEnabled(annotation->type() == core::AnnotationType::Region);
        connect(fillAction, &QAction::triggered, this, [this, id]() { emit fillHolesRequested(id); });
        menu.exec(m_impl->tree->viewport()->mapToGlobal(at));
    });
    m_impl->tree->header()->setStretchLastSection(true);
    layout->addWidget(m_impl->tree);

    setWidget(contents);

    connect(m_impl->counting, &QComboBox::currentTextChanged, this, [this](const QString& text) {
        // By text, not index: an editable combo keeps its old index while a new name is typed.
        const bool none = text.trimmed().isEmpty() || text == m_impl->counting->itemText(0);
        const std::string category = none ? std::string{} : text.trimmed().toStdString();
        if (m_impl->model != nullptr) {
            m_impl->model->setCurrentCategory(category);
        }
    });

    m_impl->tally->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_impl->tally, &QWidget::customContextMenuRequested, this, [this](const QPoint& at) {
        const QTreeWidgetItem* item = m_impl->tally->itemAt(at);
        if (item == nullptr) {
            return;
        }
        const QString label = item->text(0);
        const std::string category = label.toStdString();
        const bool configured = item->data(0, kConfiguredRole).toBool();
        // The policy flags the synthetic row; the label is never compared, so localising it cannot
        // open Rename on Unclassified, which would bulk-classify every unclassified annotation.
        const bool unclassified = item->data(0, kSyntheticRole).toBool();

        QMenu menu(m_impl->tally);
        if (!unclassified) {
            QAction* renameAction = menu.addAction(tr("Rename..."));
            connect(renameAction, &QAction::triggered, this,
                    [this, category]() { emit renameCategoryRequested(category); });
        }
        if (configured) {
            const int count = item->text(1).toInt();
            const QString removeText = count == 0
                ? tr("Remove from list")
                : tr("Remove from list (%n annotation(s) keep it)", "", count);
            QAction* removeAction = menu.addAction(removeText);
            connect(removeAction, &QAction::triggered, this,
                    [this, category]() { emit removeCategoryRequested(category); });
        }
        if (!menu.isEmpty()) {
            menu.exec(m_impl->tally->viewport()->mapToGlobal(at));
        }
    });

    // rebuildRows, not rebuild: neither control can change a tally count, and
    // categoryTally walks every annotation in the scene. Asking it per
    // keystroke produced a strip identical to the one already on screen.
    connect(m_impl->filter, &QLineEdit::textChanged, this,
            [this](const QString&) { rebuildRows(); });
    connect(m_impl->sort, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this](int) { rebuildRows(); });

    connect(m_impl->tree, &QTreeWidget::itemSelectionChanged, this, [this]() {
        if (m_impl->model == nullptr) {
            return;
        }
        const QList<QTreeWidgetItem*> selected = m_impl->tree->selectedItems();
        m_impl->model->setSelected(selected.isEmpty()
                                       ? std::string{}
                                       : selected.first()->data(0, kIdRole).toString().toStdString());
    });

    connect(m_impl->tree, &QTreeWidget::itemDoubleClicked, this,
            [this](QTreeWidgetItem* item, int) {
                if (item != nullptr) {
                    emit annotationActivated(item->data(0, kIdRole).toString().toStdString());
                }
            });
}

AnnotationListPanel::~AnnotationListPanel() = default;

void AnnotationListPanel::setAnnotationModel(app::AnnotationModel* model)
{
    if (m_impl->model == model) {
        return;
    }
    if (m_impl->model != nullptr) {
        disconnect(m_impl->model, nullptr, this, nullptr);
    }
    m_impl->model = model;

    if (m_impl->model != nullptr) {
        // Every signal that changes what the rows should say rebuilds them.
        // selectionChanged deliberately does not: it moves a highlight, and
        // rebuilding would destroy the item under the user's cursor mid-click.
        // Named for what it does, not for the member that sounds like it:
        // rebuild() refreshes the rows AND the tally, while the member
        // rebuildRows() deliberately refreshes only the rows. Every signal
        // here is a change to the annotations themselves, so every one of
        // them can move a count.
        const auto rebuildAll = [this]() { rebuild(); };
        connect(m_impl->model, &app::AnnotationModel::annotationAdded, this, [this](const std::string& id) {
            rebuild();
            const core::Annotation* added = m_impl->model->find(id);
            // Markers only, matching the model's own stamping rule. Residual, accepted: undoing the
            // deletion of a marker re-enters through the same signal (insertAt), and the model cannot
            // yet tell creation from restoration, so that marker's category is re-offered.
            if (added != nullptr && added->type() == core::AnnotationType::Point
                && !added->properties().classification.empty()) {
                emit categoryUsed(added->properties().classification);
            }
        });
        connect(m_impl->model, &app::AnnotationModel::annotationRemoved, this, rebuildAll);
        connect(m_impl->model, &app::AnnotationModel::annotationChanged, this, rebuildAll);
        // Once per reshaping gesture, not once per mouse move: a stroke that
        // opened or closed a hole changed what the row calls the shape.
        connect(m_impl->model, &app::AnnotationModel::annotationEditCompleted, this,
                [this](const std::string& id) { refreshRow(id); });
        connect(m_impl->model, &app::AnnotationModel::cleared, this, rebuildAll);
        connect(m_impl->model, &app::AnnotationModel::modelReset, this, rebuildAll);
        // A bulk retag is not a reset (MainWindow would clear the undo stack), so it has its
        // own signal -- and it must refresh the rows and the tally all the same.
        connect(m_impl->model, &app::AnnotationModel::annotationsBulkChanged, this, rebuildAll);
        // Hiding a layer drops its rows; locking one marks them.
        connect(m_impl->model, &app::AnnotationModel::layersChanged, this, rebuildAll);
        connect(m_impl->model, &app::AnnotationModel::selectionChanged, this,
                [this](const std::string& id) { applySelection(id); });
    }
    rebuild();
}

void AnnotationListPanel::setCategories(const std::vector<std::string>& categories)
{
    const QString current = m_impl->counting->currentText();
    const bool wasNone = current.trimmed().isEmpty() || current == m_impl->counting->itemText(0);
    m_impl->categories = categories;

    {
        // Load-bearing, not decoration: rebuilding the items fires currentTextChanged, whose
        // handler writes into the model's current category. Without the blocker, re-feeding the
        // list after a category joins it would silently restamp what the user is counting under.
        const QSignalBlocker blocker(m_impl->counting);
        m_impl->counting->clear();
        m_impl->counting->addItem(tr("(none)"));
        for (const std::string& category : categories) {
            m_impl->counting->addItem(QString::fromStdString(category));
        }
        if (wasNone) {
            m_impl->counting->setCurrentIndex(0);
        } else {
            // setCurrentText alone leaves currentIndex stale on an editable combo.
            const int at = m_impl->counting->findText(current, Qt::MatchFixedString);
            if (at >= 0) {
                m_impl->counting->setCurrentIndex(at);
            } else {
                m_impl->counting->setEditText(current);
            }
        }
    }
    rebuild();
}

void AnnotationListPanel::setCurrentCategory(const std::string& category)
{
    {
        // Blocked: the combo's handler would write the same value back, and on an editable combo
        // setEditText fires it with a half-updated index.
        const QSignalBlocker blocker(m_impl->counting);
        if (category.empty()) {
            m_impl->counting->setCurrentIndex(0);
        } else {
            const QString text = QString::fromStdString(category);
            const int at = m_impl->counting->findText(text, Qt::MatchFixedString);
            if (at >= 0) {
                m_impl->counting->setCurrentIndex(at);
            } else {
                m_impl->counting->setEditText(text);
            }
        }
    }
    if (m_impl->model != nullptr) {
        m_impl->model->setCurrentCategory(category);
    }
}

void AnnotationListPanel::setCountingEnabled(bool enabled)
{
    m_impl->counting->setEnabled(enabled);
}

void AnnotationListPanel::showEvent(QShowEvent* event)
{
    QDockWidget::showEvent(event);
    // rebuild() does nothing while hidden, so whatever changed in the model
    // since the dock was last visible is applied now.
    //
    // The scroll memory is dropped so a later selection change scrolls rather
    // than deciding the selection has not moved. It does NOT bring the selected
    // row into view on opening: rebuild() restores the scroll offset the list
    // had when it was last visible, which happens after applySelection and
    // therefore wins. Reopening where the user left it is the behaviour; an
    // earlier version of this comment claimed the opposite.
    m_impl->lastScrolledId.clear();
    rebuild();
}

void AnnotationListPanel::rebuild()
{
    rebuildRows();
    rebuildTally();
}

void AnnotationListPanel::rebuildRows()
{
    // Hidden docks skip the work. A reload, a bulk retag or a burst of
    // creations each rebuild every row (clear, N items, a sort), and a panel
    // nobody can see should not pay for it. showEvent() catches up. The title
    // goes unrefreshed too, which costs nothing -- it is not visible either.
    //
    // A move-drag no longer reaches here at all: setGeometry emits
    // annotationGeometryChanged, which this panel deliberately does not
    // connect, because nothing a row displays can change when a shape moves.
    // A brush stroke can change the type; refreshRow() handles that at its end.
    if (!isVisible()) {
        return;
    }

    const QSignalBlocker blocker(m_impl->tree);
    // clear() resets the scroll position; kept so a rebuild does not move the list.
    const int scrollValue = m_impl->tree->verticalScrollBar()->value();
    m_impl->tree->clear();

    if (m_impl->model == nullptr) {
        setWindowTitle(QString::fromStdString(annotationDockTitle(0, 0)));
        return;
    }

    const auto sortKey = static_cast<AnnotationSortKey>(m_impl->sort->currentData().toInt());

    const std::vector<core::Annotation>& annotations = m_impl->model->annotations();
    const auto rows = annotationRows(annotations, m_impl->filter->text().toStdString(), sortKey,
                                     rowTypeName, m_impl->model->layers());

    for (const AnnotationRow& row : rows) {
        auto* item = new QTreeWidgetItem(m_impl->tree);
        setShapeColumns(*item, row);
        item->setText(2, QString::fromStdString(row.classification));
        item->setData(0, kIdRole, QString::fromStdString(row.id));
    }

    // Deliberately untranslated: annotationDockTitle() must stay Qt-free so it
    // can be tested, which leaves it no way to call tr(). Translating the title
    // would mean moving the formatting into this panel.
    setWindowTitle(QString::fromStdString(annotationDockTitle(annotations.size(), rows.size())));

    applySelection(m_impl->model->selectedId());
    m_impl->tree->verticalScrollBar()->setValue(scrollValue);
}

void AnnotationListPanel::refreshRow(const std::string& id)
{
    // Hidden: showEvent() rebuilds every row.
    if (!isVisible() || m_impl->model == nullptr) {
        return;
    }
    const std::size_t index = m_impl->model->indexOf(id);
    if (index == app::AnnotationModel::kNotFound) {
        return;
    }
    const QString target = QString::fromStdString(id);
    for (int i = 0; i < m_impl->tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = m_impl->tree->topLevelItem(i);
        if (item->data(0, kIdRole).toString() == target) {
            setShapeColumns(*item, annotationRow(m_impl->model->annotations()[index], index, rowTypeName,
                                                 m_impl->model->layers()));
            return;
        }
    }
}

void AnnotationListPanel::rebuildTally()
{
    // Separate from the rows because the two have different inputs, and the
    // filter and sort controls change only the rows. categoryTally walks every
    // annotation in the scene; running it on each keystroke of the filter box
    // paid that walk per character to produce an identical strip. The counts
    // cannot move when the filter moves -- that is the rule the function is
    // built around -- so recomputing them there was work whose result was
    // guaranteed to be the one already on screen.
    if (!isVisible()) {
        return;
    }

    m_impl->tally->clear();
    if (m_impl->model == nullptr) {
        return;
    }

    // Over the whole model, never the filtered rows: a clinical count that moved when someone
    // typed in the filter box would be a trap.
    for (const CategoryTallyRow& row : categoryTally(m_impl->model->annotations(),
                                                     m_impl->categories)) {
        auto* item = new QTreeWidgetItem(m_impl->tally);
        item->setText(0, QString::fromStdString(row.category));
        item->setText(1, QString::number(static_cast<qulonglong>(row.count)));
        item->setData(0, kConfiguredRole, row.configured);
        item->setData(0, kSyntheticRole, row.synthetic);
    }
    const std::size_t hidden = hiddenLayerCount(m_impl->model->annotations(), m_impl->model->layers());
    m_impl->hiddenNote->setText(tr("Includes %1 on hidden layers").arg(static_cast<qulonglong>(hidden)));
    m_impl->hiddenNote->setVisible(hidden > 0);
}

void AnnotationListPanel::applySelection(const std::string& id)
{
    // Blocked so highlighting the model's selection does not look like the user
    // clicking a row, which would call setSelected again. setSelected returns
    // early on an unchanged id so the loop would terminate anyway, but relying
    // on that makes this panel's correctness a fact about another class.
    const QSignalBlocker blocker(m_impl->tree);
    m_impl->tree->clearSelection();
    if (id.empty()) {
        m_impl->lastScrolledId.clear();
        return;
    }
    const bool selectionMoved = (id != m_impl->lastScrolledId);
    m_impl->lastScrolledId = id;
    const QString target = QString::fromStdString(id);
    for (int i = 0; i < m_impl->tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = m_impl->tree->topLevelItem(i);
        if (item->data(0, kIdRole).toString() == target) {
            item->setSelected(true);
            if (selectionMoved) {
                m_impl->tree->scrollToItem(item);
            }
            return;
        }
    }
}

bool AnnotationListPanel::eventFilter(QObject* watched, QEvent* event)
{
    const bool onCounting = m_impl->counting != nullptr &&
                            (watched == m_impl->counting || watched == m_impl->counting->lineEdit());
    if (onCounting) {
        // Asked of the view rather than remembered: the popup opens and closes
        // without telling this panel, and a stale flag here would either break
        // keyboard selection or let the accident back in.
        const QAbstractItemView* popup = m_impl->counting->view();
        const bool popupVisible = popup != nullptr && popup->isVisible();
        if (event->type() == QEvent::KeyPress) {
            const auto* keyEvent = static_cast<QKeyEvent*>(event);
            if (countingComboSwallowsKey(keyEvent->key(), popupVisible)) {
                return true;
            }
        } else if (event->type() == QEvent::Wheel && countingComboSwallowsWheel(popupVisible)) {
            return true;
        }
    }
    return QDockWidget::eventFilter(watched, event);
}

void AnnotationListPanel::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Delete && m_impl->tree->hasFocus()) {
        const QList<QTreeWidgetItem*> selected = m_impl->tree->selectedItems();
        if (!selected.isEmpty()) {
            emit deleteRequested(selected.first()->data(0, kIdRole).toString().toStdString());
            event->accept();
            return;
        }
    }
    QDockWidget::keyPressEvent(event);
}

} // namespace slideio::viewer::ui
