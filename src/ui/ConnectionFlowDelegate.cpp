#include "ConnectionFlowDelegate.h"
#include "ConnectionModel.h"
#include "Contrast.h"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QAbstractItemView>
#include <QPainter>
#include <QPalette>
#include <QTableView>
#include <QTextDocument>
#include <QTextOption>
#include <QTreeView>

namespace {

// Pick endpoint accent colors that read on both light and dark themes.
// We detect the theme from the row's background luminance: dark base ->
// use brighter accents; light base -> use deeper accents.
struct FlowColors {
    QString muted;   // proto tag, arrow
    QString src;    // source endpoint
    QString dst;    // destination endpoint
};

FlowColors pickFlowColors(const QStyleOptionViewItem &option, bool selected,
                          const QColor &injectedSrc, const QColor &injectedDst,
                          const QColor &under)
{
    // On the selected row everything has to read against the highlight
    // background — bail out to a single contrasting color so we don't end
    // up with low-contrast colored text on the highlight bar.
    if (selected) {
        const QColor hl = option.palette.color(QPalette::HighlightedText);
        // Not the palette's disabled colour, which themes put close to the
        // highlight itself.
        const QColor bg = option.palette.color(QPalette::Highlight);
        QColor muted = hl;
        muted.setAlphaF(0.7F);
        if (qiftop::ui::contrastRatio(qiftop::ui::blended(muted, bg), bg) < 4.5)
            muted = hl;
        return { muted.name(QColor::HexArgb),
                 hl.name(QColor::HexArgb),
                 hl.name(QColor::HexArgb) };
    }
    const QColor base = option.palette.color(QPalette::Base);
    const bool   dark = base.lightness() < 128;
    const QColor muted = option.palette.color(QPalette::PlaceholderText);
    // Prefer the active theme's injected accents (set by
    // MainWindow::applySettingsToUi from GuiTheme); fall back to the
    // hand-picked, luminance-aware defaults when none were injected (the
    // "System" theme path, so behaviour is unchanged out of the box).
    // Source = cool, destination = warm.
    QColor src = injectedSrc.isValid() ? injectedSrc
                     : (dark ? QColor(0x6CB6FF) : QColor(0x0B5FA5)); // blue
    QColor dst = injectedDst.isValid() ? injectedDst
                     : (dark ? QColor(0xF0B86E) : QColor(0xA0521B)); // amber
    if (under.isValid()) {
        src = qiftop::ui::readable(src, under);
        dst = qiftop::ui::readable(dst, under);
    }
    return { muted.name(QColor::HexArgb),
             src  .name(QColor::HexArgb),
             dst  .name(QColor::HexArgb) };
}

// Colour for a group-header chip "kind", using the configurable chip
// palette (distinct from the flow-row peer colours). Selected rows fall
// back to HighlightedText for contrast; invalid palette entries fall
// back to the theme's muted colour. Adjusted where they would be hard to read
// on the theme's background.
QString chipColor(const QStyleOptionViewItem &option, bool selected,
                  const QString &kind, const ChipPalette &pal)
{
    if (selected)
        return option.palette.color(QPalette::HighlightedText).name(QColor::HexArgb);
    const QColor muted = option.palette.color(QPalette::PlaceholderText);
    const auto pick = [&](const QColor &c) {
        return qiftop::ui::readable(c.isValid() ? c : muted,
                                    option.palette.color(QPalette::Base)).name();
    };
    if (kind == QLatin1String("process") || kind == QLatin1String("container")
        || kind == QLatin1String("iface"))
        return pick(pal.primary);
    if (kind == QLatin1String("user"))
        return pick(pal.user);
    if (kind == QLatin1String("id"))
        return pick(pal.id);
    // pid / cmdline / count → detail colour.
    return pick(pal.detail);
}

void resetDoc(QTextDocument &doc, const QStyleOptionViewItem &option)
{
    doc.clear();
    doc.setTextWidth(-1);
    doc.setDocumentMargin(0);
    doc.setDefaultFont(option.font);
    QTextOption wrap;
    wrap.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    doc.setDefaultTextOption(wrap);
}

void buildGroupDoc(QTextDocument &doc,
                   const QStyleOptionViewItem &option,
                   const QVariantList &chips,
                   const ChipPalette &pal)
{
    const bool selected = option.state & QStyle::State_Selected;
    QStringList spans;
    for (const QVariant &v : chips) {
        const QVariantMap m = v.toMap();
        const QString text = m.value(QStringLiteral("text")).toString().toHtmlEscaped();
        const QString kind = m.value(QStringLiteral("kind")).toString();
        const QString color = chipColor(option, selected, kind, pal);
        const bool bold = (kind == QLatin1String("process")
                           || kind == QLatin1String("container")
                           || kind == QLatin1String("iface"));
        spans << QStringLiteral("<span style=\"color:%1;%2\">%3</span>")
                     .arg(color,
                          bold ? QStringLiteral("font-weight:bold;") : QString(),
                          text);
    }
    const QString sep = QStringLiteral(
        " <span style=\"color:%1;\">·</span> ")
        .arg(option.palette.color(QPalette::PlaceholderText).name(QColor::HexArgb));

    resetDoc(doc, option);
    doc.setHtml(spans.join(sep));
}

void buildDoc(QTextDocument &doc,
              const QStyleOptionViewItem &option,
              const QModelIndex &index,
              bool colorCode,
              const QColor &injectedSrc,
              const QColor &injectedDst,
              const QColor &under)
{
    const QString proto  = index.data(ConnectionModel::ProtoTextRole).toString().toHtmlEscaped();
    const QString local  = index.data(ConnectionModel::LocalTextRole).toString().toHtmlEscaped();
    const QString remote = index.data(ConnectionModel::RemoteTextRole).toString().toHtmlEscaped();

    const bool selected = option.state & QStyle::State_Selected;
    const FlowColors c  = pickFlowColors(option, selected, injectedSrc, injectedDst, under);

    // Direction-aware ordering: outbound -> src=local; inbound -> src=remote;
    // unknown -> default to local→remote (matches non-aggregated view).
    const auto dirVar = index.data(ConnectionModel::DirectionRole);
    const int  dir    = dirVar.isValid() ? dirVar.toInt() : 0;
    const bool srcIsLocal = (dir != int(Direction::Inbound));
    const QString srcText = srcIsLocal ? local  : remote;
    const QString dstText = srcIsLocal ? remote : local;

    // Proto label: always upright, never italic, even when the row is stale
    // (the FontRole italic is applied to the whole row by the view; we
    // override it here for the proto tag so the user always sees the same
    // typographic signature).
    const QString protoSpan = QStringLiteral(
        "<span style=\"color:%1; font-style:normal;\">[%2]</span>")
        .arg(c.muted, proto);

    QString html;
    if (colorCode) {
        html = QStringLiteral(
            "%1"
            " <b style=\"color:%2;\">%3</b>"
            " <span style=\"color:%4;\">→</span>"
            " <b style=\"color:%5;\">%6</b>"
        ).arg(protoSpan, c.src, srcText, c.muted, c.dst, dstText);
    } else {
        html = QStringLiteral(
            "%1"
            " <b>%2</b>"
            " <span style=\"color:%3;\">→</span>"
            " <b>%4</b>"
        ).arg(protoSpan, srcText, c.muted, dstText);
    }

    resetDoc(doc, option);
    doc.setHtml(html);
}

} // namespace

// Returns the group-header chip document when `index` is a group row
// (GroupChipsRole non-empty), else the normal flow-endpoint document.
static void chooseDoc(QTextDocument &doc,
                      const QStyleOptionViewItem &option,
                      const QModelIndex &index,
                      bool colorCode,
                      const ChipPalette &chipPalette,
                      const QColor &injectedSrc,
                      const QColor &injectedDst,
                      const QColor &under = {})
{
    const QVariantList chips =
        index.data(ConnectionModel::GroupChipsRole).toList();
    if (!chips.isEmpty()) {
        buildGroupDoc(doc, option, chips, chipPalette);
        return;
    }
    buildDoc(doc, option, index, colorCode, injectedSrc, injectedDst, under);
}

void ConnectionFlowDelegate::paint(QPainter *painter,
                                   const QStyleOptionViewItem &option,
                                   const QModelIndex &index) const
{
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);
    opt.text.clear();

    // Paint the row-spanning gauge background ourselves; suppress the
    // default style's redundant background fill if we did so.
    const bool ownBg = paintGaugeBackground(painter, option, index);
    const QColor under = adaptToBackground(opt, index, ownBg);

    const QWidget *widget = opt.widget;
    QStyle *style = widget ? widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);

    const QRect textRect = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, widget);

    chooseDoc(m_doc, opt, index, m_colorCode, m_chipPalette, m_flowSrc, m_flowDst, under);
    m_doc.setTextWidth(textRect.width());

    painter->save();
    painter->translate(textRect.left(),
                       textRect.top() + qMax(0.0, (textRect.height() - m_doc.size().height()) / 2));
    QAbstractTextDocumentLayout::PaintContext ctx;
    ctx.palette.setColor(QPalette::Text,
                         opt.palette.color(opt.state & QStyle::State_Selected
                                               ? QPalette::HighlightedText
                                               : QPalette::Text));
    ctx.clip = QRect(0, 0, textRect.width(), textRect.height());
    m_doc.documentLayout()->draw(painter, ctx);
    painter->restore();
}

QSize ConnectionFlowDelegate::sizeHint(const QStyleOptionViewItem &option,
                                       const QModelIndex &index) const
{
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);

    chooseDoc(m_doc, opt, index, m_colorCode, m_chipPalette, m_flowSrc, m_flowDst);

    // Measure at the live column width so wrapped content (long IPv6
    // endpoints in a narrow window) reports its true multi-line height
    // — only the affected row grows (the view takes the per-row max of
    // all columns' sizeHints, and only the Flow column wraps). Fall
    // back to the unwrapped single-line width before the view has laid
    // out (column width 0).
    int colWidth = 0;
    if (auto *tree = qobject_cast<QTreeView*>(view()))
        colWidth = tree->columnWidth(index.column());
    else if (auto *table = qobject_cast<QTableView*>(view()))
        colWidth = table->columnWidth(index.column());
    if (colWidth > 8) {
        m_doc.setTextWidth(colWidth - 6);   // small text margin
    } else {
        m_doc.setTextWidth(-1);
    }
    const QSize hint = m_doc.size().toSize();
    return {hint.width(), hint.height() + 4};
}
