#pragma once

#include <QAccessible>
#include <QTreeView>

// QTreeView re-measures every row a dataChanged() covers, whatever the roles.
// Here that is thousands of rows on every poll, each laying out a text
// document, although only the text of the Flow column can change a height and
// it almost never does. So: measure only when the roles don't rule it out.
class ConnectionTreeView : public QTreeView {
public:
    using QTreeView::QTreeView;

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
};
