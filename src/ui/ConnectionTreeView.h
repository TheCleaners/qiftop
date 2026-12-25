#pragma once

#include <QAccessible>
#include <QHeaderView>
#include <QScopedValueRollback>
#include <QTreeView>

// QTreeView re-measures every row a dataChanged() covers, whatever the roles.
// Here that is thousands of rows on every poll, each laying out a text
// document, although only the text of the Flow column can change a height and
// it almost never does. So: measure only when the roles don't rule it out.
class ConnectionTreeView : public QTreeView {
public:
    using QTreeView::QTreeView;

    // The column takes the width the others leave, but at least `minWidth`: then
    // the view scrolls sideways.
    void setStretchColumn(int column, int minWidth)
    {
        m_stretchColumn = column;
        m_stretchMin    = minWidth;
        const auto update = [this] { updateStretch(); };
        connect(header(), &QHeaderView::sectionResized, this, update);
        connect(header(), &QHeaderView::geometriesChanged, this, update);
        updateStretch();
    }
    void updateStretch()
    {
        if (m_stretchColumn < 0 || m_updatingStretch || header()->count() <= m_stretchColumn)
            return;
        const QScopedValueRollback guard(m_updatingStretch, true);
        int others = 0;
        for (int i = 0; i < header()->count(); ++i)
            if (i != m_stretchColumn) others += header()->sectionSize(i); // 0 when hidden
        const bool fits = viewport()->width() - others >= m_stretchMin;
        header()->setSectionResizeMode(m_stretchColumn, fits ? QHeaderView::Stretch
                                                             : QHeaderView::Fixed);
        if (!fits && !header()->isSectionHidden(m_stretchColumn))
            header()->resizeSection(m_stretchColumn, m_stretchMin);
    }

    void dataChanged(const QModelIndex &topLeft, const QModelIndex &bottomRight,
                     const QList<int> &roles = {}) override
    {
        if (roles.isEmpty() || roles.contains(Qt::SizeHintRole))
            QTreeView::dataChanged(topLeft, bottomRight, roles);
        else if (QAccessible::isActive())
            // Skipping QTreeView's version is the point.
            // NOLINTNEXTLINE(bugprone-parent-virtual-call)
            QAbstractItemView::dataChanged(topLeft, bottomRight, roles);
        else
            // Not the base class: it asks where the rows are, for which older
            // Qt versions (6.4) measure every row above the visible ones. Nor
            // indexAt(), which carries out a pending layout. However many
            // calls there are, this is one repaint of what is visible.
            viewport()->update();
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QTreeView::resizeEvent(event);
        updateStretch();
    }

private:
    int  m_stretchColumn   = -1;
    int  m_stretchMin      = 0;
    bool m_updatingStretch = false;
};
