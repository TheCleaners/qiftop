#include "tui/Screen.h"

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cwchar>
#include <langinfo.h>
#include <string>
#include <termios.h>
#include <unistd.h>

// ncurses last: it defines lower-case macros (erase, move, refresh, timeout…)
// that would clash with Qt/STL identifiers if included before them.
#include "tui/Curses.h"
#include "tui/KeyDecoder.h"

namespace qiftop::tui {

namespace {

// Map the backend-agnostic attr bits to ncurses A_* attributes.
long ncursesAttr(int bits)
{
    long a = A_NORMAL;
    if (bits & attr::Bold)      a |= A_BOLD;
    if (bits & attr::Dim)       a |= A_DIM;
    if (bits & attr::Reverse)   a |= A_REVERSE;
    if (bits & attr::Underline) a |= A_UNDERLINE;
    return a;
}

void putLine(int y, const QString &s);

// Convert a QString to a wchar_t string. On Linux/BSD wchar_t is 4 bytes, so
// QString::toWCharArray emits one UCS-4 code point per character — exactly
// what the wide curses API wants.
std::wstring toWide(const QString &s)
{
    std::wstring w(s.size() + 1, L'\0');
    const int n = s.toWCharArray(w.data());
    w.resize(n < 0 ? 0 : n);
    return w;
}

// Write `s` at (y, x) through the WIDE curses API. The narrow addstr() path
// pushes raw UTF-8 bytes, which only renders correctly where the curses lib
// does multibyte→cell decoding (Linux ncurses). BSD base curses places each
// byte in its own cell, garbling box-drawing and other multibyte glyphs.
// add_wch/addwstr is portable across ncurses and BSD curses.
void putAt(int y, int x, const QString &s)
{
    const std::wstring w = toWide(printable(s));
    mvaddwstr(y, x, w.c_str());
}

void putLine(int y, const QString &s)
{
    putAt(y, 0, s);
}

} // namespace

Screen::Screen() : m_keys(std::make_unique<KeyDecoder>()) {}
Screen::~Screen() { shutdown(); }

void Screen::init()
{
    if (m_active)
        return;
    // Wide-character curses output requires a UTF-8 LC_CTYPE. Honour the
    // user's environment first; if that yields a non-UTF-8 codeset (e.g. a
    // bare "C"/POSIX locale over SSH), fall back to a known UTF-8 locale so
    // box-drawing and other multibyte glyphs still render. Without this the
    // wide API would fail to encode non-ASCII and the frames garble.
    std::setlocale(LC_ALL, "");
    if (const char *cs = nl_langinfo(CODESET); !cs || std::string(cs) != "UTF-8") {
        for (const char *loc : {"C.UTF-8", "en_US.UTF-8", "POSIX.UTF-8"}) {
            if (std::setlocale(LC_ALL, loc)) {
                std::setlocale(LC_CTYPE, loc);
                break;
            }
        }
    }
    initscr();
    cbreak();
    // Ctrl+S would stop the output, and with it the whole program.
    if (termios tio{}; tcgetattr(STDIN_FILENO, &tio) == 0) {
        tio.c_iflag &= ~static_cast<tcflag_t>(IXON);
        tcsetattr(STDIN_FILENO, TCSANOW, &tio);
        def_prog_mode();
    }
    noecho();
    nodelay(stdscr, TRUE);
    keypad(stdscr, TRUE);
    curs_set(0);
    // https://no-color.org
    if (has_colors() && qEnvironmentVariableIsEmpty("NO_COLOR")) {
        start_color();
        use_default_colors();
        m_hasColor = true;
        m_color256 = (COLORS >= 256);
    }
    m_active = true;
    applyTheme();
}

void Screen::shutdown()
{
    if (!m_active)
        return;
    endwin();
    m_active = false;
}

void Screen::setTheme(const Theme &theme)
{
    m_theme = theme;
    if (m_active)
        applyTheme();
}

void Screen::applyTheme()
{
    if (!m_active || !m_hasColor)
        return;
    const int n = static_cast<int>(Role::Count);
    for (int i = 0; i < n; ++i) {
        const ThemeColor &c = m_theme.roles[i];
        init_pair(static_cast<short>(i + 1),
                  static_cast<short>(c.fg),
                  static_cast<short>(c.bg));
    }
    // Gauge-fill pairs (256-colour only): same role fg, the theme's gauge
    // background tint — a subtle fill behind readable text. Pairs n+1..2n.
    if (m_color256 && m_theme.gaugeBg >= 0) {
        for (int i = 0; i < n; ++i)
            init_pair(static_cast<short>(n + 1 + i),
                      static_cast<short>(m_theme.roles[i].fg),
                      static_cast<short>(m_theme.gaugeBg));
    }
}

int Screen::paintGauge(int y, int width, double fraction, Role role, long extra) const
{
    if (!m_active || width <= 0 || fraction <= 0.0)
        return 0;
    int fill = static_cast<int>(std::lround(fraction * width));
    if (fill <= 0)
        fill = 1;            // a visible sliver for any non-zero traffic
    fill = std::min(fill, width);
    const int r = static_cast<int>(role);
    if (m_color256 && m_theme.gaugeBg >= 0) {
        // Re-colour the filled cells to (role fg, gauge bg) without touching
        // the glyphs — the Qt RowGaugeDelegate "tint behind text" look.
        mvchgat(y, 0, fill, extra | ncursesAttr(m_theme[role].attr),
                static_cast<short>(static_cast<int>(Role::Count) + 1 + r), nullptr);
    } else {
        // Fallback for 8-colour / mono: reverse-video the filled region.
        const short pair = m_hasColor ? static_cast<short>(r + 1) : 0;
        mvchgat(y, 0, fill, extra | A_REVERSE | ncursesAttr(m_theme[role].attr), pair, nullptr);
    }
    return fill;
}

long Screen::attrFor(Role r) const
{
    const ThemeColor &c = m_theme[r];
    long a = ncursesAttr(c.attr);
    if (m_hasColor)
        a |= COLOR_PAIR(static_cast<int>(r) + 1);
    return a;
}

int Screen::rows() const { return m_active ? getmaxy(stdscr) : 0; }
int Screen::cols() const { return m_active ? getmaxx(stdscr) : 0; }

int Screen::bodyHeight(bool notice) const
{
    const int h = rows() - 3 - (notice ? 1 : 0); // title bar, menu bar, column header
    return h > 0 ? h : 0;
}

void Screen::render(const Frame &f)
{
    if (!m_active)
        return;
    erase();

    const int width = cols();
    const int height = rows();
    if (width < 20 || height < 4) {
        putAt(0, 0, fitCell(QStringLiteral("Window too small"), width));
        refresh();
        return;
    }

    // Fill an entire chrome line with a role's colour so lines 0 & 1 read as
    // part of the "UI" (a coloured title bar + menu bar) distinct from content.
    const auto fillLine = [&](int y, Role role) {
        attrset(attrFor(role));
        putAt(y, 0, QString(width, QLatin1Char(' ')));
    };

    // --- line 0: title / tab bar (UI chrome) ---
    fillLine(0, Role::TitleBar);
    {
        int x = 0;
        for (int i = 0; i < f.tabs.size(); ++i) {
            const QString label = QStringLiteral(" %1 ").arg(f.tabs[i]);
            // Active tab pops; inactive tabs blend into the title bar.
            attrset(attrFor(i == f.activeTab ? Role::TabActive : Role::TitleBar));
            putAt(0, x, label);
            x += cellWidth(label) + 1;
        }
        for (const QString &text : f.summary) {
            const int sx = width - cellWidth(text) - 1;
            if (sx < x)
                continue;            // try the next, shorter one
            attrset(attrFor(Role::TitleBar));
            putAt(0, sx, text);
            break;
        }
        attrset(A_NORMAL);
    }

    // --- line 1: menu / key-help bar (UI chrome) ---
    fillLine(1, Role::Footer);
    if (!f.inputPrompt.isEmpty()) {
        const int room = std::max(1, width - cellWidth(f.inputPrompt) - 3);
        QString text = f.input;
        while (cellWidth(text) > room)
            text.remove(0, text.size() > 1 && text[0].isHighSurrogate() ? 2 : 1);
        QString line = QStringLiteral(" %1%2\u2588").arg(f.inputPrompt, text);
        if (cellWidth(line) + 3 + cellWidth(f.inputHint) < width)
            line += QStringLiteral("   ") + f.inputHint;
        attrset(attrFor(Role::Footer));
        putAt(1, 0, fitCell(line, width));
        attrset(A_NORMAL);
    } else if (!f.footerHints.isEmpty()) {
        // Structured menu bar: each key glyph pops in the MenuKey colour, its
        // label follows in the Footer colour, items separated by " · ". Stops
        // cleanly at the right edge.
        int x = 1;
        for (int i = 0; i < f.footerHints.size(); ++i) {
            const KeyHint &h = f.footerHints[i];
            const int need = cellWidth(h.key) + (h.desc.isEmpty() ? 0 : 1 + cellWidth(h.desc));
            if (i > 0 && x + need > width)
                break;                 // whole hints only
            attrset(attrFor(Role::MenuKey));
            putAt(1, x, h.key);
            x += cellWidth(h.key);
            QString lbl = h.desc.isEmpty() ? QStringLiteral(" ")
                                           : QStringLiteral(" %1").arg(h.desc);
            if (i + 1 < f.footerHints.size())
                lbl += QStringLiteral(" \u00b7 "); // middle dot separator
            if (x + cellWidth(lbl) > width)
                lbl = lbl.left(prefixForCells(lbl, std::max(0, width - x)));
            attrset(attrFor(Role::Footer));
            putAt(1, x, lbl);
            x += cellWidth(lbl);
        }
        attrset(A_NORMAL);
    } else {
        attrset(attrFor(Role::Footer));
        putAt(1, 0, fitCell(f.footer, width));
        attrset(A_NORMAL);
    }

    // --- columns (laid out by TuiApp, see layoutColumns) ---
    const QList<Column> &cols = f.columns;
    const QList<int> &w = f.colWidths;
    const int n = static_cast<int>(std::min(cols.size(), w.size()));

    const auto rowText = [&](const QStringList &cells) {
        QString line;
        for (int c = 0; c < n; ++c) {
            if (w[c] <= 0)
                continue;
            if (!line.isEmpty())
                line += QString(kColumnGap, QLatin1Char(' '));
            const QString cell = c < cells.size() ? cells[c] : QString();
            line += fitCell(cell, w[c], cols[c].rightAlign);
        }
        return line;
    };

    // --- header ---
    {
        QStringList headers;
        for (int c = 0; c < n; ++c) {
            QString h = cols[c].title;
            if (c == f.sortCol)
                h += f.sortDesc ? QStringLiteral(" \u25bc") : QStringLiteral(" \u25b2");
            headers << h;
        }
        attrset(attrFor(Role::Header));
        putLine(2, rowText(headers));
        attrset(A_NORMAL);
    }

    // --- body (starts at line 3: title bar, menu bar, header above) ---
    const int body = bodyHeight(!f.notice.isEmpty());
    const int total = static_cast<int>(f.rows.size());
    const bool showMore = body > 1 && (f.scrollOffset + body) < total;
    const int dataLines = showMore ? body - 1 : body;
    int shown = 0;
    for (int i = 0; i < dataLines && (f.scrollOffset + i) < total; ++i) {
        const int idx = f.scrollOffset + i;
        const Role role = idx < f.rowRoles.size() ? f.rowRoles[idx] : Role::Normal;
        const bool isCursor = (idx == f.cursor);
        attrset(attrFor(role));
        putLine(3 + i, rowText(f.rows[idx]));
        attrset(A_NORMAL);
        const double frac = idx < f.rowGauge.size() ? f.rowGauge[idx] : 0.0;
        if (isCursor) {
            // Current line: keep the bandwidth gauge but mark it bold+underline
            // (don't replace it with a flat bar — the gauge is information).
            const long emph = A_BOLD | A_UNDERLINE;
            const int fill = paintGauge(3 + i, width, frac, role, emph);
            if (fill < width) {
                const short pair = m_hasColor
                    ? static_cast<short>(static_cast<int>(role) + 1) : 0;
                mvchgat(3 + i, fill, width - fill,
                        emph | ncursesAttr(m_theme[role].attr), pair, nullptr);
            }
        } else {
            // Row-spanning bandwidth gauge painted over the text.
            paintGauge(3 + i, width, frac, role);
        }
        ++shown;
    }
    const int below = total - (f.scrollOffset + shown);
    if (showMore && below > 0) {
        attrset(attrFor(Role::Stale));
        putLine(3 + shown,
                fitCell(QStringLiteral("  … +%1 more (↓ to scroll)").arg(below),
                        width, false));
        attrset(A_NORMAL);
    }

    if (total == 0 && body > 0 && !f.emptyText.isEmpty()) {
        attrset(attrFor(Role::Normal));
        const QStringList lines = wrapToWidth(f.emptyText, std::max(10, width - 4));
        for (int i = 0; i < lines.size() && 1 + i < body; ++i)
            putAt(4 + i, 2, lines[i]);
        attrset(A_NORMAL);
    }
    if (!f.notice.isEmpty()) {
        attrset(attrFor(Role::Accent) | A_REVERSE);
        // The last cell stays free: writing it scrolls some terminals.
        putAt(height - 1, 0, fitCell(QStringLiteral(" ! ") + f.notice, width - 1));
        attrset(A_NORMAL);
    }

    // --- modal panel (drawn last, on top of everything) ---
    if (f.modal.visible)
        renderModal(f.modal);

    refresh();
}

void Screen::renderModal(const ModalPanel &s)
{
    if (!m_active)
        return;
    const int W = cols();
    const int H = rows();
    if (W < 30 || H < 8) {
        attrset(attrFor(Role::Accent) | A_REVERSE);
        putAt(H - 1, 0, fitCell(QStringLiteral(" Enlarge the window to see this panel (Esc closes it)"), W - 1));
        attrset(A_NORMAL);
        return;
    }

    // Widest "label   value" line, plus the help/title/footer, bounds the box.
    int contentW = cellWidth(s.title) + 2;
    for (const SettingRow &it : s.items)
        contentW = std::max<int>(contentW, cellWidth(it.label) + 5 + cellWidth(it.value));
    for (const SettingRow &it : s.items)
        contentW = std::max<int>(contentW, cellWidth(it.help));
    contentW = std::max<int>(contentW, cellWidth(s.footer));

    const int innerW = std::min(W - 4, std::max(40, contentW));
    const int boxW   = innerW + 2;                       // + side borders

    // For read-only info panels, lay the items out as a wrapped definition
    // list: a fixed label column, then the value WORD-WRAPPED into the
    // remaining width (continuation lines indented under the value). This is
    // what keeps a long key-help description / exe path / cmdline from
    // overflowing the dialog and garbling the column alignment.
    struct VLine { QString label; QString value; bool labelStart; };
    QList<VLine> vlines;
    int labelColW = 0;
    if (!s.selectable) {
        // Width of the label column = 2-space indent + the widest VALUE-bearing
        // label (headings/spacers span the whole row, so they don't count) +
        // a 2-space gutter so the longest label never touches its value.
        int maxLabel = 0;
        for (const SettingRow &it : s.items)
            if (!it.value.isEmpty())
                maxLabel = std::max<int>(maxLabel, cellWidth(it.label));
        constexpr int kIndent = 2, kGutter = 2;
        labelColW = kIndent + std::min(maxLabel, innerW / 2) + kGutter;
        const int valueColW = std::max(8, innerW - labelColW);
        for (const SettingRow &it : s.items) {
            if (it.value.isEmpty()) {                      // heading / pre-formatted
                for (const QString &l : wrapToWidth(it.label, innerW - 2))
                    vlines << VLine{l, QString(), true};
                continue;
            }
            const QStringList wrapped = wrapToWidth(it.value, valueColW);
            for (int k = 0; k < wrapped.size(); ++k)
                vlines << VLine{k == 0 ? it.label : QString(), wrapped[k], k == 0};
        }
    }

    // Inner content rows (between the borders): blank, N content lines, blank,
    // [help (selectable only)], footer. The title lives in the top border.
    // Help wraps rather than being cut: reserve room for the longest one, so
    // the box doesn't change size while moving through the list.
    int helpLines = 0;
    if (s.selectable)
        for (const SettingRow &it : s.items)
            helpLines = std::max<int>(helpLines, wrapToWidth(it.help, innerW).size());
    const int contentLines = s.selectable ? int(s.items.size()) : int(vlines.size());
    // More than fits: give up the blank lines, then scroll.
    const int pad = contentLines + helpLines + 5 <= H ? 1 : 0;
    const int visibleLines = std::clamp(H - 3 - helpLines - 2 * pad, 1, std::max(1, contentLines));
    const int maxScroll = std::max(0, contentLines - visibleLines);
    const int first = s.selectable ? std::clamp(s.selected - visibleLines + 1, 0, maxScroll)
                                   : std::clamp(s.scroll, 0, maxScroll);
    m_modalMaxScroll = s.selectable ? 0 : maxScroll;
    m_modalPage      = std::max(1, visibleLines - 1);
    const int innerH = visibleLines + 2 * pad + helpLines + 1;
    const int boxH   = innerH + 2;
    const int x0 = (W - boxW) / 2;
    const int y0 = std::max(0, (H - boxH) / 2);

    const long border = attrFor(Role::Accent);
    const long normal = attrFor(Role::Normal);
    const long sel    = attrFor(Role::TabActive);
    const long help   = attrFor(Role::Footer);

    const auto borderRow = [&](int y, QChar fill) {
        QString line(boxW, fill);
        attrset(border);
        putAt(y, x0, line);
        attrset(A_NORMAL);
    };
    const auto put = [&](int y, const QString &text, long a) {
        const QString body = fitCell(text, innerW);
        attrset(border);
        mvaddwstr(y, x0, L"\u2502"); // │ left border
        attrset(a);
        putAt(y, x0 + 1, body);
        attrset(border);
        mvaddwstr(y, x0 + 1 + innerW, L"\u2502"); // │ right border
        attrset(A_NORMAL);
    };

    int y = y0;
    // Top border with title.
    {
        QString top = QStringLiteral("\u250c"); // ┌
        QString title = QStringLiteral(" %1 ").arg(s.title);
        if (cellWidth(title) > boxW - 2)
            title = fitCell(title, boxW - 2);
        const int dashes = boxW - 2 - cellWidth(title);
        const int left = dashes / 2;
        top += QString(left, QChar(0x2500));
        top += title;
        top += QString(dashes - left, QChar(0x2500));
        top += QStringLiteral("\u2510"); // ┐
        attrset(border);
        putAt(y, x0, top);
        attrset(A_NORMAL);
    }
    ++y;
    if (pad)
        put(y++, QString(), normal);
    if (!s.selectable) {
        // Read-only info panel: render the wrapped definition-list lines. The
        // label column is drawn in the Accent role (bold/colour) so field
        // names stand out; continuation lines are indented under the value.
        const long labelAttr = attrFor(Role::Accent);
        for (int i = first; i < first + visibleLines && i < vlines.size(); ++i) {
            const VLine &vl = vlines[i];
            if (vl.value.isEmpty() && vl.labelStart) {
                // Heading / pre-formatted line — whole line in Accent.
                put(y, QStringLiteral("  ") + vl.label, labelAttr);
                ++y;
                continue;
            }
            QString row = QStringLiteral("  ");
            if (!vl.label.isEmpty())
                row += vl.label;
            // Pad to the value column; if a label is unexpectedly wider than
            // the column, still keep one space so it never touches the value.
            if (cellWidth(row) < labelColW)
                row += QString(labelColW - cellWidth(row), QLatin1Char(' '));
            else if (!vl.value.isEmpty())
                row += QLatin1Char(' ');
            row += vl.value;
            put(y, row, normal);
            // Overpaint the label span (first line of an item only) in Accent.
            if (vl.labelStart && !vl.label.isEmpty()) {
                attrset(labelAttr);
                putAt(y, x0 + 1, QStringLiteral("  ") + vl.label);
                attrset(A_NORMAL);
            }
            ++y;
        }
    } else
    for (int i = first; i < first + visibleLines && i < s.items.size(); ++i) {
        const SettingRow &it = s.items[i];
        const bool selected = (i == s.selected);
        const QString marker = selected ? QStringLiteral("\u25b8 ") : QStringLiteral("  "); // ▸
        // "▸ Label" left, "[value]" right.
        const QString value = QStringLiteral("[%1]").arg(it.value);
        QString row = marker + it.label;
        const int gap = innerW - cellWidth(row) - cellWidth(value);
        if (gap > 0)
            row += QString(gap, QLatin1Char(' '));
        row += value;
        put(y++, row, selected ? sel : normal);
    }
    if (pad)
        put(y++, QString(), normal);
    // Help line for the selected item (selectable panels only).
    if (s.selectable) {
        const QString h = (s.selected >= 0 && s.selected < s.items.size())
                               ? s.items[s.selected].help
                               : QString();
        const QStringList lines = wrapToWidth(h, innerW);
        for (int i = 0; i < helpLines; ++i)
            put(y++, i < lines.size() ? lines[i] : QString(), help);
    }
    // Footer key hints.
    QString footer = s.footer;
    if (m_modalMaxScroll > 0)
        footer = QStringLiteral("PgUp/PgDn scroll (%1\u2013%2 of %3) \u00b7 ")
                     .arg(first + 1).arg(first + visibleLines).arg(contentLines) + footer;
    put(y++, footer, help);
    // Bottom border.
    borderRow(y, QChar(0x2500));
    // Redraw bottom corners over the filled line.
    attrset(border);
    mvaddwstr(y, x0, L"\u2514");                 // └
    mvaddwstr(y, x0 + boxW - 1, L"\u2518");      // ┘
    attrset(A_NORMAL);
}

} // namespace qiftop::tui
