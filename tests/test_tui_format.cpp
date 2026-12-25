// Unit tests for the pure-logic TUI formatting + sorting (src/tui/TuiFormat.h).
// No ncurses, no event loop.

#include <clocale>
#include <QHostAddress>
#include <QTest>

#include "tui/Expansion.h"
#include "tui/TuiFormat.h"

using namespace qiftop::tui;
using qiftop::aggregate::ConnectionAggregator;
using qiftop::aggregate::InterfaceAggregator;

namespace {

InterfaceAggregator::Row ifaceRow(const QString &name, double rxRate,
                                  quint64 rxBytes, bool up = true)
{
    InterfaceAggregator::Row r;
    r.current.name    = name;
    r.current.isUp    = up;
    r.current.rxBytes = rxBytes;
    r.rxRate          = rxRate;
    return r;
}

ConnectionAggregator::Row connRow(const char *remote, double rxRate)
{
    ConnectionAggregator::Row r;
    r.current.remote.address = QHostAddress(QString::fromLatin1(remote));
    r.rxRate                 = rxRate;
    return r;
}

} // namespace

class TestTuiFormat : public QObject {
    Q_OBJECT

private slots:
    // Any user can name a process like that.
    void placeholdersInNamesStay()
    {
        Connection c;
        c.process.pid  = 5000008;
        c.process.comm = QStringLiteral("%1%n%2");
        QCOMPARE(groupLabelFor(GroupBy::Process, c), QStringLiteral("%1%n%2 [5000008]"));
    }

    void columnsMatchView()
    {
        // Connections: [flow][RX rate][TX rate][RX total][TX total].
        // Interfaces add [MTU][State][Err/Drop] (the Qt-UI-style extra info).
        QCOMPARE(columnsFor(View::Interfaces).size(), 8);
        QCOMPARE(columnsFor(View::Connections).size(), 5);
        // Column 0 (name/flow) is left-aligned; rate columns (1..) right.
        QVERIFY(!columnsFor(View::Connections)[0].rightAlign);
        QVERIFY(columnsFor(View::Connections)[1].rightAlign);
        // Numeric columns are fixed-width (kills per-frame jitter); name flexes.
        QCOMPARE(columnsFor(View::Connections)[0].fixedWidth, 0);
        QCOMPARE(columnsFor(View::Connections)[1].fixedWidth, kRateW);
        QCOMPARE(columnsFor(View::Interfaces)[5].title, QStringLiteral("MTU"));
        QCOMPARE(columnsFor(View::Interfaces)[6].title, QStringLiteral("State"));
    }

    // Dynamic Connections columns: the optional Process/Container columns are
    // appended only when the caller passes the (already cap+pref-gated) flag,
    // and dropped when grouping by that key (GUI-parity redundancy rule).
    void dynamicOptionalColumns()
    {
        const auto ids = [](const QList<Column> &cols) {
            QList<ColumnId> out;
            for (const Column &c : cols) out << c.id;
            return out;
        };

        // Neither optional → the classic 5-column flat layout.
        QCOMPARE(columnsFor(View::Connections, {false, false}).size(), 5);

        // Process only → appended after the four traffic columns.
        const QList<Column> proc = columnsFor(View::Connections, {true, false});
        QCOMPARE(proc.size(), 6);
        QCOMPARE(proc.last().id, ColumnId::Process);
        QVERIFY(proc.last().hideable);
        QCOMPARE(proc.last().fixedWidth, kProcessW);

        // Container only.
        const QList<Column> cont = columnsFor(View::Connections, {false, true});
        QCOMPARE(cont.size(), 6);
        QCOMPARE(cont.last().id, ColumnId::Container);

        // Both → Process then Container, in that order.
        QCOMPARE(ids(columnsFor(View::Connections, {true, true})),
                 (QList<ColumnId>{ColumnId::Flow, ColumnId::RxRate, ColumnId::TxRate,
                                  ColumnId::RxTotal, ColumnId::TxTotal,
                                  ColumnId::Process, ColumnId::Container}));

        // Grouped-redundancy rule: the grouped-by column is dropped (its value
        // is in the group header). GroupBy::Process hides Process; Container stays.
        QVERIFY(!ids(columnsFor(View::Connections, {true, true}, GroupBy::Process))
                     .contains(ColumnId::Process));
        QVERIFY(ids(columnsFor(View::Connections, {true, true}, GroupBy::Process))
                    .contains(ColumnId::Container));
        QVERIFY(!ids(columnsFor(View::Connections, {true, true}, GroupBy::Container))
                     .contains(ColumnId::Container));
        QVERIFY(ids(columnsFor(View::Connections, {true, true}, GroupBy::Container))
                    .contains(ColumnId::Process));
        // GroupBy::Interface makes neither redundant → both stay.
        QCOMPARE(columnsFor(View::Connections, {true, true}, GroupBy::Interface).size(), 7);

        // The Fields-overlay column set always lists both optional columns,
        // independent of grouping, so the user can always toggle them.
        QCOMPARE(overlayColumnsFor(View::Connections).size(), 7);
        QCOMPARE(overlayColumnsFor(View::Interfaces).size(), 8);
    }

    // Stable sort-field tokens survive a column being hidden/reordered (the
    // reason the persisted sort migrated off positional integers), and the
    // legacy positional index maps to the right ColumnId for upgrading users.
    void columnIdTokensAndLegacyMapping()
    {
        for (ColumnId id : {ColumnId::Flow, ColumnId::RxRate, ColumnId::Process,
                            ColumnId::Container, ColumnId::Interface, ColumnId::ErrDrop})
            QCOMPARE(columnIdFromToken(columnIdToken(id), ColumnId::Flow), id);
        // Unknown token → fallback.
        QCOMPARE(columnIdFromToken(QStringLiteral("nope"), ColumnId::TxRate), ColumnId::TxRate);
        // Legacy positional indices (pre-0.3.1) map to the stable ids.
        QCOMPARE(columnIdForLegacyIndex(View::Connections, 1), ColumnId::RxRate);
        QCOMPARE(columnIdForLegacyIndex(View::Interfaces, 0), ColumnId::Interface);
        QCOMPARE(columnIdForLegacyIndex(View::Interfaces, 6), ColumnId::State);
        // visualIndexForColumn returns -1 when the field's column is hidden.
        const QList<Column> flat = columnsFor(View::Connections);
        QCOMPARE(visualIndexForColumn(flat, ColumnId::RxRate), 1);
        QCOMPARE(visualIndexForColumn(flat, ColumnId::Process), -1);
    }

    void interfaceCells()
    {
        const QStringList cells = cellsForInterface(ifaceRow(QStringLiteral("eth0"), 0, 0, true));
        QCOMPARE(cells.size(), 8);
        QVERIFY(cells[0].startsWith(QStringLiteral("eth0")));
        // State column (index 6) reflects up/down (operState 0 -> isUp fallback).
        QCOMPARE(cells[6], QStringLiteral("up"));
        QCOMPARE(cellsForInterface(ifaceRow(QStringLiteral("x"), 0, 0, false))[6],
                 QStringLiteral("down"));
        // Err/Drop column (index 7) is "<errs>/<drops>".
        QCOMPARE(cells[7], QStringLiteral("0/0"));
    }

    void operStateLabels()
    {
        QCOMPARE(operStateText(6, false), QStringLiteral("up"));
        QCOMPARE(operStateText(2, true),  QStringLiteral("down"));
        QCOMPARE(operStateText(5, false), QStringLiteral("dormant"));
        QCOMPARE(operStateText(0, true),  QStringLiteral("up"));   // fallback to isUp
        QCOMPARE(operStateText(0, false), QStringLiteral("down"));
    }

    void scaleAndGaugeFraction()
    {
        // niceScale rounds up to 1/2/5 × 10^k.
        QCOMPARE(niceScale(0.0), 1024.0);
        QVERIFY(niceScale(900.0) >= 900.0);
        QVERIFY(niceScale(1.5e6) >= 1.5e6);
        // gaugeFraction is the row's combined rate against the view scale,
        // clamped to [0,1]. Screen turns this into a background fill width.
        QCOMPARE(gaugeFraction(100, 100), 1.0);
        QCOMPARE(gaugeFraction(0, 100), 0.0);
        QCOMPARE(gaugeFraction(50, 100), 0.5);
        QCOMPARE(gaugeFraction(200, 100), 1.0);  // clamped
        QCOMPARE(gaugeFraction(5, 0), 0.0);       // guard against /0
    }

    void connectionCellsRenderFlow()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        Connection c;
        c.proto          = L4Proto::Tcp;
        c.local.address  = QHostAddress(QStringLiteral("10.0.0.1"));
        c.local.port     = 5000;
        c.remote.address = QHostAddress(QStringLiteral("1.1.1.1"));
        c.remote.port    = 443;
        c.direction      = Direction::Outbound;
        agg.updateConnections({c});
        QCOMPARE(agg.rowCount(), 1);

        const QStringList cells = cellsForConnection(agg, agg.rowAt(0));
        QCOMPARE(cells.size(), 5);
        QVERIFY(cells[0].contains(QStringLiteral("TCP")));
        QVERIFY(cells[0].contains(QStringLiteral("10.0.0.1:5000")));
        QVERIFY(cells[0].contains(QStringLiteral("1.1.1.1:443")));
        QVERIFY(cells[0].contains(QChar(0x2192))); // →
    }

    // cellsForConnection is column-driven: passing an explicit column list adds
    // the matching Process / Container cells, index-aligned with the columns.
    void connectionCellsAreColumnDriven()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        Connection c;
        c.proto          = L4Proto::Tcp;
        c.local.address  = QHostAddress(QStringLiteral("10.0.0.1"));
        c.local.port     = 5000;
        c.remote.address = QHostAddress(QStringLiteral("1.1.1.1"));
        c.remote.port    = 443;
        c.process        = {4242, QStringLiteral("nginx"), {}, {}, 33};
        c.container      = {QStringLiteral("docker"), QStringLiteral("abcdef123456"),
                            QStringLiteral("web")};
        agg.updateConnections({c});

        const QList<Column> cols = columnsFor(View::Connections, {true, true});
        const QStringList cells = cellsForConnection(agg, agg.rowAt(0), cols);
        QCOMPARE(cells.size(), cols.size());          // 7
        QCOMPARE(cells.size(), 7);
        // Process cell: comm [pid]; Container cell: runtime:name.
        QCOMPARE(cells[5], QStringLiteral("nginx [4242]"));
        QCOMPARE(cells[6], QStringLiteral("docker:web"));
    }

    // Process/Container cell-text edge cases: unattributed flows surface the
    // attribution reason; host flows read "(host)".
    void attributionCellText()
    {
        // Resolved process → "comm [pid]".
        Connection r;
        r.process = {99, QStringLiteral("curl"), {}, {}, 0};
        QCOMPARE(processCellText(r), QStringLiteral("curl [99]"));

        // Unattributed: the reason label, not a blank cell.
        Connection fwd;  fwd.reason = AttributionReason::Forwarded;
        QVERIFY(processCellText(fwd).contains(QStringLiteral("forwarded")));
        Connection orph; orph.reason = AttributionReason::Orphaned;
        QVERIFY(processCellText(orph).contains(QStringLiteral("orphaned")));
        Connection nos;  nos.reason = AttributionReason::NoLocalSocket;
        QVERIFY(processCellText(nos).contains(QStringLiteral("no socket")));

        // Container cells: host vs runtime:name vs nested-chain hint.
        Connection host;
        QCOMPARE(containerCellText(host), QStringLiteral("(host)"));
        Connection dock;
        dock.container = {QStringLiteral("docker"), QStringLiteral("abcdef123456"),
                          QStringLiteral("web")};
        QCOMPARE(containerCellText(dock), QStringLiteral("docker:web"));
    }

    // Parity with the GUI's "hide the redundant column when grouped by that
    // key" fix (PR #28). The TUI now HAS Process/Container columns, so the
    // invariant is no longer "by construction" — it's enforced by columnsFor()'s
    // grouped-redundancy rule. When grouped By Process the Process column is
    // dropped (the group header already names the process); same for Container.
    // The grouped child row therefore never repeats what the header shows, AND
    // the OTHER attribution column is still available. Locks the rule so a
    // refactor can't silently bring the duplication back.
    void groupedChildRowDropsRedundantColumn()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        Connection c;
        c.proto            = L4Proto::Tcp;
        c.local.address    = QHostAddress(QStringLiteral("10.0.0.1"));
        c.local.port       = 5000;
        c.remote.address   = QHostAddress(QStringLiteral("1.1.1.1"));
        c.remote.port      = 443;
        c.process          = {4242, QStringLiteral("nginx"), {}, {}, 0};
        c.process.uid      = 33;
        c.container.runtime = QStringLiteral("docker");
        c.container.id      = QStringLiteral("abcdef123456");
        c.container.name    = QStringLiteral("web");
        agg.updateConnections({c});
        QCOMPARE(agg.rowCount(), 1);

        const auto cellTexts = [&](GroupBy grp) {
            const QList<Column> cols = columnsFor(View::Connections, {true, true}, grp);
            return cellsForConnection(agg, agg.rowAt(0), cols);
        };

        // Grouped By Process: no Process cell anywhere in the child row (the
        // comm is in the header), but the Container cell IS present.
        const QStringList byProc = cellTexts(GroupBy::Process);
        QVERIFY(std::none_of(byProc.cbegin(), byProc.cend(),
                             [](const QString &s){ return s.contains(QStringLiteral("nginx")); }));
        QVERIFY(std::any_of(byProc.cbegin(), byProc.cend(),
                            [](const QString &s){ return s.contains(QStringLiteral("web")); }));

        // Grouped By Container: the Container cell is gone, Process stays.
        const QStringList byCont = cellTexts(GroupBy::Container);
        QVERIFY(std::none_of(byCont.cbegin(), byCont.cend(),
                             [](const QString &s){ return s.contains(QStringLiteral("web")); }));
        QVERIFY(std::any_of(byCont.cbegin(), byCont.cend(),
                            [](const QString &s){ return s.contains(QStringLiteral("nginx")); }));

        // Flat / grouped-by-interface: both attribution columns present.
        const QStringList flat = cellTexts(GroupBy::None);
        QVERIFY(std::any_of(flat.cbegin(), flat.cend(),
                            [](const QString &s){ return s.contains(QStringLiteral("nginx")); }));
        QVERIFY(std::any_of(flat.cbegin(), flat.cend(),
                            [](const QString &s){ return s.contains(QStringLiteral("web")); }));

        // The group header DOES carry the grouped attribute (no information lost).
        QVERIFY(groupLabelFor(GroupBy::Process, c).contains(QStringLiteral("nginx")));
        QVERIFY(groupLabelFor(GroupBy::Container, c).contains(QStringLiteral("web")));

        // groupHeaderCells leaves the optional columns empty (the value lives in
        // the label / group-info window, not a per-column cell).
        const QList<Column> cols = columnsFor(View::Connections, {true, true});
        const QStringList hdr = groupHeaderCells(cols, QStringLiteral("nginx [4242]"),
                                                 0, 0, 0, 0);
        QCOMPARE(hdr.size(), cols.size());
        QCOMPARE(hdr[5], QString());   // Process column cell empty in a header
        QCOMPARE(hdr[6], QString());   // Container column cell empty in a header
    }

    void interfaceSortByRateDesc()
    {
        const QList<InterfaceAggregator::Row> rows = {
            ifaceRow(QStringLiteral("a"), 10, 0),
            ifaceRow(QStringLiteral("b"), 90, 0),
            ifaceRow(QStringLiteral("c"), 50, 0),
        };
        // RxRate field (combined; tx==0 so == rx rate), descending.
        const QList<int> desc = sortedInterfaceIndices(rows, ColumnId::RxRate, true);
        QCOMPARE(desc, (QList<int>{1, 2, 0}));
        const QList<int> asc = sortedInterfaceIndices(rows, ColumnId::RxRate, false);
        QCOMPARE(asc, (QList<int>{0, 2, 1}));
    }

    void interfaceSortByNameAsc()
    {
        const QList<InterfaceAggregator::Row> rows = {
            ifaceRow(QStringLiteral("wlan0"), 0, 0),
            ifaceRow(QStringLiteral("eth0"), 0, 0),
            ifaceRow(QStringLiteral("lo"), 0, 0),
        };
        // Interface field = name, ascending => eth0, lo, wlan0.
        QCOMPARE(sortedInterfaceIndices(rows, ColumnId::Interface, false),
                 (QList<int>{1, 2, 0}));
    }

    void connectionSortByRateDesc()
    {
        const QList<ConnectionAggregator::Row> rows = {
            connRow("1.1.1.1", 5),
            connRow("2.2.2.2", 100),
            connRow("3.3.3.3", 40),
        };
        QCOMPARE(sortedConnectionIndices(rows, ColumnId::RxRate, true),
                 (QList<int>{1, 2, 0}));
    }

    // Process/Container sort keys: Process sorts by pid, Container by name/id
    // with host flows sorted last (the \u0001 sentinel prefix).
    void cellsAreMeasuredNotCounted()
    {
        // Control characters take one cell (shown as a replacement character).
        QCOMPARE(cellWidth(QStringLiteral("a\x1b[31mb")), 7);
        QCOMPARE(printable(QStringLiteral("x\ny")), QStringLiteral("x\uFFFDy"));
        for (const ushort c : {0x1b, 0x9b, 0x202e})
            QCOMPARE(printable(QString(QChar(c))), QString(QChar(0xFFFD)));
        const QString emoji = QStringLiteral("\U0001F600ok");
        QCOMPARE(printable(emoji), emoji);
        for (int w = 1; w < 8; ++w)
            QCOMPARE(cellWidth(fitCell(QStringLiteral("abcdef"), w)), w);
        QCOMPARE(fitCell(QStringLiteral("ab"), 4, true), QStringLiteral("  ab"));

        if (!std::setlocale(LC_CTYPE, "C.UTF-8") || ::wcwidth(L'\u65e5') != 2)
            QSKIP("no UTF-8 locale for the double-width part");
        const QString jp = QStringLiteral("\u65e5\u672c\u8a9e");
        QCOMPARE(cellWidth(jp), 6);
        QCOMPARE(cellWidth(fitCell(jp, 3)), 3);   // one character and the ellipsis
        QCOMPARE(cellWidth(fitCell(jp, 4)), 4);   // never half a character
    }

    void narrowTerminalsDropColumns_data()
    {
        QTest::addColumn<int>("width");
        QTest::addColumn<QList<ColumnId>>("shown");
        using C = ColumnId;
        QTest::newRow("200") << 200 << QList<C>{C::Flow, C::RxRate, C::TxRate, C::RxTotal,
                                                C::TxTotal, C::Process, C::Container};
        QTest::newRow("100") << 100 << QList<C>{C::Flow, C::RxRate, C::TxRate, C::Process};
        QTest::newRow("80")  << 80  << QList<C>{C::Flow, C::RxRate, C::TxRate, C::Process};
        QTest::newRow("60")  << 60  << QList<C>{C::Flow, C::RxRate, C::TxRate};
        QTest::newRow("40")  << 40  << QList<C>{C::Flow, C::RxRate};
    }
    void narrowTerminalsDropColumns()
    {
        QFETCH(int, width);
        QFETCH(QList<ColumnId>, shown);
        const auto cols = columnsFor(View::Connections, {true, true});
        const QList<int> w = layoutColumns(cols, width, ColumnId::RxRate);
        QCOMPARE(w.size(), cols.size());
        QList<ColumnId> got;
        int total = -kColumnGap;
        for (int i = 0; i < w.size(); ++i) {
            if (w[i] <= 0) continue;
            got << cols[i].id;
            total += w[i] + kColumnGap;
        }
        QCOMPARE(got, shown);
        QCOMPARE(total, width);              // no overflow, no gap
        // The sorted column outlives the ones that would normally stay.
        const QList<int> byTotal = layoutColumns(cols, 60, ColumnId::TxTotal);
        QVERIFY(byTotal[4] > 0);
    }

    void connectionSortByAttribution()
    {
        QList<ConnectionAggregator::Row> rows(3);
        rows[0].current.process = {300, QStringLiteral("c"), {}, {}, 0};
        rows[1].current.process = {100, QStringLiteral("a"), {}, {}, 0};
        rows[2].current.process = {200, QStringLiteral("b"), {}, {}, 0};
        // Ascending by name.
        QCOMPARE(sortedConnectionIndices(rows, ColumnId::Process, false),
                 (QList<int>{1, 2, 0}));

        QList<ConnectionAggregator::Row> crows(3);
        crows[0].current.container = {QStringLiteral("docker"), QStringLiteral("id"),
                                      QStringLiteral("zeta")};
        crows[1].current.container = {};                       // host
        crows[2].current.container = {QStringLiteral("docker"), QStringLiteral("id"),
                                      QStringLiteral("alpha")};
        // Ascending → (host) first (the \u0001 sentinel sorts low), then alpha, zeta.
        QCOMPARE(sortedConnectionIndices(crows, ColumnId::Container, false),
                 (QList<int>{1, 2, 0}));
    }

    void fieldsOverlayModel()
    {
        // Fields overlay lists every column; only the active sort field shows a
        // direction marker, and it flips with the descending flag.
        const QList<Column> cols = columnsFor(View::Connections);
        const QList<SettingRow> desc = fieldRows(cols, ColumnId::RxRate, true);
        QCOMPARE(desc.size(), cols.size());
        QVERIFY(desc[1].value.contains(QStringLiteral("desc")));
        QVERIFY(!desc[0].value.contains(QStringLiteral("desc")));  // non-sort: no dir
        QVERIFY(!desc[1].label.isEmpty());
        QVERIFY(!desc[1].help.isEmpty());
        const QList<SettingRow> asc = fieldRows(cols, ColumnId::Flow, false);
        QVERIFY(asc[0].value.contains(QStringLiteral("asc")));
        QVERIFY(!asc[1].value.contains(QStringLiteral("asc")));

        // Mandatory columns read "fixed"; the overlay column set's optional
        // columns read x or blank (available; the screen adds the brackets) or "unavailable" (cap missing).
        QList<Column> overlay = overlayColumnsFor(View::Connections);
        for (Column &c : overlay) {                 // annotate as TuiApp does
            if (c.id == ColumnId::Process)   { c.available = true;  c.visible = true; }
            if (c.id == ColumnId::Container) { c.available = false; c.visible = true; }
        }
        const QList<SettingRow> rows = fieldRows(overlay, ColumnId::RxRate, true);
        QVERIFY(rows[0].value.startsWith(QStringLiteral("fixed")));      // Flow
        // Process available + visible → "x".
        const int procIdx = visualIndexForColumn(overlay, ColumnId::Process);
        QCOMPARE(rows[procIdx].value.trimmed(), QStringLiteral("x"));
        // Container unavailable (cap missing) → "unavailable".
        const int contIdx = visualIndexForColumn(overlay, ColumnId::Container);
        QCOMPARE(rows[contIdx].value, QStringLiteral("unavailable"));
    }

    void groupingKeysAndLabels()
    {
        Connection c;
        c.iface = QStringLiteral("eth0");
        // Interface grouping keys off the iface name.
        QCOMPARE(groupKeyFor(GroupBy::Interface, c), QStringLiteral("eth0"));
        QCOMPARE(groupLabelFor(GroupBy::Interface, c), QStringLiteral("eth0"));
        Connection bare;  // no iface -> unattributed bucket (empty key)
        QVERIFY(groupKeyFor(GroupBy::Interface, bare).isEmpty());
        QCOMPARE(groupLabelFor(GroupBy::Interface, bare), QStringLiteral("(unattributed)"));

        // Container grouping includes the runtime so docker/podman never collide.
        Connection d; d.container = {QStringLiteral("docker"), QStringLiteral("abc123"), QStringLiteral("web")};
        Connection p; p.container = {QStringLiteral("podman"), QStringLiteral("abc123"), QStringLiteral("web")};
        QVERIFY(groupKeyFor(GroupBy::Container, d) != groupKeyFor(GroupBy::Container, p));
        QVERIFY(groupLabelFor(GroupBy::Container, d).contains(QStringLiteral("docker")));
        QCOMPARE(groupLabelFor(GroupBy::Container, bare), QStringLiteral("(no container)"));

        // Process grouping: routed/NAT flows (Forwarded) get their own bucket,
        // distinct from "(unattributed)" (empty key) and from any pid group.
        Connection fwd;  fwd.reason  = AttributionReason::Forwarded;
        Connection gone; gone.reason = AttributionReason::Orphaned;
        QVERIFY(groupKeyFor(GroupBy::Process, gone).isEmpty());
        QCOMPARE(groupLabelFor(GroupBy::Process, gone), QStringLiteral("(unattributed)"));
        QVERIFY(!groupKeyFor(GroupBy::Process, fwd).isEmpty());
        QVERIFY(groupKeyFor(GroupBy::Process, fwd) != groupKeyFor(GroupBy::Process, gone));
        QCOMPARE(groupLabelFor(GroupBy::Process, fwd), QStringLiteral("(forwarded)"));
        Connection owned; owned.process.pid = 2; owned.process.comm = QStringLiteral("x");
        owned.reason = AttributionReason::Forwarded;   // pid always wins
        QVERIFY(groupKeyFor(GroupBy::Process, owned) != groupKeyFor(GroupBy::Process, fwd));
        // Other groupings ignore the reason.
        QVERIFY(groupKeyFor(GroupBy::Interface, fwd).isEmpty());

        // Process grouping uses pid+comm; unattributed when pid==0.
        Connection pr; pr.process = {1234, QStringLiteral("curl"), {}, {}, 0};
        QVERIFY(groupLabelFor(GroupBy::Process, pr).contains(QStringLiteral("curl")));
        QVERIFY(groupLabelFor(GroupBy::Process, pr).contains(QStringLiteral("1234")));
        QCOMPARE(groupLabelFor(GroupBy::Process, bare), QStringLiteral("(unattributed)"));

        QCOMPARE(groupByName(GroupBy::None), QStringLiteral("off"));
        QCOMPARE(groupByName(GroupBy::Container), QStringLiteral("container"));
        // Round-trip via groupByFromName (CLI / config parsing, with aliases).
        QCOMPARE(groupByFromName(QStringLiteral("iface")), GroupBy::Interface);
        QCOMPARE(groupByFromName(QStringLiteral("PROCESS")), GroupBy::Process);
        QCOMPARE(groupByFromName(QStringLiteral("off")), GroupBy::None);
        QCOMPARE(groupByFromName(QStringLiteral("bogus")), GroupBy::Count); // unrecognised
    }

    // wrapToWidth: word-wrap with hard-break for over-long tokens (the helper
    // behind the modal dialogs' wrapped value column).
    void wrapToWidthWordWrap()
    {
        // Simple word wrap at a boundary.
        QCOMPARE(wrapToWidth(QStringLiteral("the quick brown fox"), 9),
                 (QStringList{QStringLiteral("the quick"), QStringLiteral("brown fox")}));
        // Fits on one line → single element.
        QCOMPARE(wrapToWidth(QStringLiteral("short"), 20),
                 (QStringList{QStringLiteral("short")}));
        // Empty → one empty line (so a spacer renders as a blank row).
        QCOMPARE(wrapToWidth(QString(), 10), (QStringList{QString()}));
        // Every line is within the width.
        for (const QString &l : wrapToWidth(
                 QStringLiteral("page up down half page navigation keys here"), 12))
            QVERIFY(l.size() <= 12);
    }

    void wrapToWidthHardBreaksLongToken()
    {
        // A token longer than the width (e.g. a long path / cmdline) is split
        // across lines rather than overflowing.
        const QString path = QStringLiteral("/usr/lib/x86_64-linux-gnu/very/long/path/binary");
        const QStringList lines = wrapToWidth(path, 10);
        for (const QString &l : lines)
            QVERIFY(l.size() <= 10);
        // Reassembling the (space-free) token reproduces it.
        QCOMPARE(lines.join(QString()), path);
        // Width <= 0 is clamped to 1, not a crash / infinite loop.
        QVERIFY(!wrapToWidth(QStringLiteral("ab"), 0).isEmpty());
    }

    // groupDetailRows: the group-info window content (Enter on a header).
    void groupDetailRowsContent()
    {
        Connection rep;
        rep.process = {4242, QStringLiteral("postgres"), {}, {}, 0};
        rep.process.uid = 70;
        const auto labels = [](const QList<SettingRow> &rs) {
            QStringList out; for (const auto &r : rs) out << r.label; return out;
        };
        // Process group, no on-demand details yet: bulk fields + aggregates.
        auto rows = groupDetailRows(GroupBy::Process, rep,
                                    1000.0, 500.0, 4096, 2048, 7, nullptr);
        const QStringList l = labels(rows);
        QVERIFY(l.contains(QStringLiteral("Process")));
        QVERIFY(l.contains(QStringLiteral("PID")));
        QVERIFY(l.contains(QStringLiteral("UID")));
        QVERIFY(l.contains(QStringLiteral("Flows")));
        QVERIFY(l.contains(QStringLiteral("RX rate")));
        QVERIFY(!l.contains(QStringLiteral("Exe")));   // not fetched yet

        // With on-demand details, exe/cmdline/cwd appear.
        qiftop::backend::ProcessDetails pd;
        pd.pid = 4242; pd.exe = QStringLiteral("/usr/lib/postgresql/bin/postgres");
        pd.cmdline = QStringLiteral("postgres -D /var/lib/pg");
        pd.cwd = QStringLiteral("/var/lib/pg");
        rows = groupDetailRows(GroupBy::Process, rep,
                               1000.0, 500.0, 4096, 2048, 7, &pd);
        const QStringList l2 = labels(rows);
        QVERIFY(l2.contains(QStringLiteral("Exe")));
        QVERIFY(l2.contains(QStringLiteral("Cmdline")));
        QVERIFY(l2.contains(QStringLiteral("Cwd")));

        // Interface group: shows the interface + aggregates, no process fields.
        Connection eth; eth.iface = QStringLiteral("eth0"); eth.ifIndex = 2;
        const QStringList li = labels(groupDetailRows(GroupBy::Interface, eth,
                                                      0, 0, 0, 0, 3, nullptr));
        QVERIFY(li.contains(QStringLiteral("Interface")));
        QVERIFY(!li.contains(QStringLiteral("PID")));
    }

    // orderedGroupIndices: the group-display-order policy behind
    // m_sortWithinGroups (default vs classic).
    void groupOrderingPolicy()
    {
        // Three groups. minSrc = first-appearance position (stable, source
        // order). Aggregates differ so the two policies diverge.
        QList<GroupSummary> g;
        g << GroupSummary{ 10.0, 0.0, 100, 0, /*minSrc*/0, QStringLiteral("eth0")  };
        g << GroupSummary{500.0, 0.0, 700, 0, /*minSrc*/1, QStringLiteral("wlan0") };
        g << GroupSummary{ 70.0, 0.0, 300, 0, /*minSrc*/2, QStringLiteral("lo")    };

        const ColumnId rxRateCol = ColumnId::RxRate;

        // sortWithinGroups (default): group order FROZEN at first-appearance
        // (minSrc) regardless of sort column/direction.
        QCOMPARE(orderedGroupIndices(g, rxRateCol, /*desc*/true,  /*within*/true),
                 (QList<int>{0, 1, 2}));
        QCOMPARE(orderedGroupIndices(g, rxRateCol, /*desc*/false, /*within*/true),
                 (QList<int>{0, 1, 2}));

        // Classic: order groups by the sort column's aggregate.
        // RX rate desc → wlan0(500), lo(70), eth0(10).
        QCOMPARE(orderedGroupIndices(g, rxRateCol, /*desc*/true,  /*within*/false),
                 (QList<int>{1, 2, 0}));
        // RX rate asc → eth0(10), lo(70), wlan0(500).
        QCOMPARE(orderedGroupIndices(g, rxRateCol, /*desc*/false, /*within*/false),
                 (QList<int>{0, 2, 1}));

        // Classic on the Flow column orders by label (case-insensitive).
        // asc → eth0, lo, wlan0.
        QCOMPARE(orderedGroupIndices(g, ColumnId::Flow, /*desc*/false, /*within*/false),
                 (QList<int>{0, 2, 1}));
    }

    // Equal aggregates fall back to the stable minSrc tiebreak (no shuffling).
    void groupOrderingStableTiebreak()
    {
        QList<GroupSummary> g;
        g << GroupSummary{100.0, 0.0, 0, 0, 0, QStringLiteral("a")};
        g << GroupSummary{100.0, 0.0, 0, 0, 1, QStringLiteral("b")};
        g << GroupSummary{100.0, 0.0, 0, 0, 2, QStringLiteral("c")};
        // All equal on RX rate → keep first-appearance order in both directions.
        QCOMPARE(orderedGroupIndices(g, ColumnId::RxRate, true,  false), (QList<int>{0, 1, 2}));
        QCOMPARE(orderedGroupIndices(g, ColumnId::RxRate, false, false), (QList<int>{0, 1, 2}));
    }

    void detailRows()
    {
        // Interface detail: a label/value row per field; optional fields still
        // listed with an em-dash (the bug fix — they used to render blank/"…").
        const QList<SettingRow> ifl =
            interfaceDetailRows(ifaceRow(QStringLiteral("eth0"), 0, 0, true));
        QVERIFY(ifl.size() >= 8);
        const auto hasLabel = [](const QList<SettingRow> &rs, const QString &l) {
            return std::any_of(rs.cbegin(), rs.cend(),
                               [&](const SettingRow &r){ return r.label == l; });
        };
        QVERIFY(hasLabel(ifl, QStringLiteral("MTU")));
        QVERIFY(hasLabel(ifl, QStringLiteral("State")));
        for (const SettingRow &r : ifl) {           // no blank values
            QVERIFY(!r.label.isEmpty());
            QVERIFY(!r.value.isEmpty());
        }

        // Connection detail includes the 5-tuple, direction AND process/
        // container rows (shown in every view mode, flat included).
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        Connection c;
        c.proto = L4Proto::Tcp;
        c.local.address  = QHostAddress(QStringLiteral("10.0.0.1")); c.local.port = 5000;
        c.remote.address = QHostAddress(QStringLiteral("1.1.1.1"));  c.remote.port = 443;
        c.direction = Direction::Outbound;
        c.process = {4242, QStringLiteral("curl"), {}, {}, 1000};
        c.container = {QStringLiteral("docker"), QStringLiteral("abc123"), QStringLiteral("web")};
        agg.updateConnections({c});
        const QList<SettingRow> cl = connectionDetailRows(agg, agg.rowAt(0));
        QVERIFY(hasLabel(cl, QStringLiteral("Direction")));
        QVERIFY(hasLabel(cl, QStringLiteral("Process")));
        QVERIFY(hasLabel(cl, QStringLiteral("Container")));

        // Stable keys: interface = name, connection = 5-tuple key().
        QCOMPARE(interfaceKey(ifaceRow(QStringLiteral("wlan0"), 0, 0)), QStringLiteral("wlan0"));
        QCOMPARE(connectionKey(agg.rowAt(0)), agg.rowAt(0).current.key());
    }

    void expansionStateIsKeyedAndReusable()
    {
        // The reusable inline-expand pattern (parked for future hierarchical
        // views): keyed by identity, toggles, bounded by retainOnly.
        ExpansionState ex;
        QVERIFY(ex.isEmpty());
        QVERIFY(!ex.isExpanded(QStringLiteral("a")));
        QVERIFY(ex.toggle(QStringLiteral("a")));        // returns new state (open)
        QVERIFY(ex.isExpanded(QStringLiteral("a")));
        QVERIFY(!ex.toggle(QStringLiteral("a")));       // back to collapsed
        QVERIFY(ex.apply(QStringLiteral("b"), +1));     // explicit expand
        QVERIFY(ex.apply(QStringLiteral("c"), +1));
        QCOMPARE(ex.count(), 2);
        QVERIFY(!ex.apply(QStringLiteral("b"), -1));    // explicit collapse
        QCOMPARE(ex.count(), 1);                        // only "c" remains
        ex.expand(QStringLiteral("gone"));
        ex.retainOnly({QStringLiteral("c")});           // drop keys not present
        QVERIFY(ex.isExpanded(QStringLiteral("c")));
        QVERIFY(!ex.isExpanded(QStringLiteral("gone")));
        QCOMPARE(ex.count(), 1);
    }
};

QTEST_MAIN(TestTuiFormat)
#include "test_tui_format.moc"
