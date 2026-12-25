#pragma once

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
        else
            QAbstractItemView::dataChanged(topLeft, bottomRight, roles); // repaint
    }
};
