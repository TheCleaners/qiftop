#pragma once

// ncursesw rendering seam for nqiftop. All raw curses calls live here so the
// rest of the app is curses-agnostic (a notcurses backend could replace this
// class). It owns the terminal lifecycle (init/shutdown) and paints a Frame.

#include <QList>
#include <QString>
#include <QStringList>

#include <memory>

#include "tui/TuiFormat.h"

namespace qiftop::tui {

class KeyDecoder;   // not included here: it pulls in the curses macros

// A modal panel painted on top of the table (top's `f` fields screen /
// aptitude's Options dialog). Reused by both the Settings panel and the Fields
// (sort) selector. When visible, Screen draws a bordered, centred box over the
// body and shows the selected row's help line.
struct ModalPanel {
    bool                 visible = false;
    bool                 selectable = true; // false = read-only info panel
    QString              title;
    QList<SettingRow>    items;
    int                  selected = 0;
    int                  scroll   = 0; // first visible line (read-only panels)
    QString              footer;   // key hints for the modal
};

// Everything Screen needs to paint one frame. TuiApp builds this each redraw.
struct KeyHint {
    QString key;    // e.g. "q", "Tab", "s/f" — rendered in the MenuKey colour
    QString desc;   // e.g. "quit"            — rendered in the Footer colour
};

struct Frame {
    QStringList   tabs;              // e.g. {"Interfaces", "Connections"}
    int           activeTab = 0;
    QStringList   summary;           // right side of the title bar: the longest that fits
    QList<Column> columns;           // header + alignment for the active view
    QList<int>    colWidths;         // cells per column (parallel); 0 = not shown
    int           sortCol  = 0;
    bool          sortDesc = true;
    QList<QStringList> rows;         // ALL rows (already sorted), each = cells
    QList<Role>   rowRoles;          // per-row colour role (parallel to rows)
    QList<double> rowGauge;          // per-row bandwidth fraction [0,1] (parallel)
    int           scrollOffset = 0;  // index of the first visible body row
    int           cursor = -1;       // selected body row (absolute index; -1 none)
    QString       footer;            // plain key-help line (status messages)
    QString       inputPrompt;       // non-empty: the menu bar is an input line
    QString       input;             // text being typed (its end stays visible)
    QString       inputHint;         // shown after the text when there is room
    QString       notice;            // warning on the last line; costs a body row
    QString       emptyText;         // shown when there are no rows
    QList<KeyHint> footerHints;      // structured menu bar: keys pop vs labels
    ModalPanel    modal;             // when .visible, painted over the body
};

class Screen {
public:
    Screen();
    ~Screen();

    void init();                       // setlocale + initscr + raw/noecho/...
    void shutdown();                   // endwin (idempotent, signal-safe)
    [[nodiscard]] bool active() const { return m_active; }

    // Install a theme. May be called before or after init(); colour pairs are
    // (re)registered if the terminal supports colour.
    void setTheme(const Theme &theme);
    [[nodiscard]] const QString &themeName() const { return m_theme.name; }

    // Terminal colour capability (for the About panel).
    [[nodiscard]] bool hasColor() const { return m_hasColor; }
    [[nodiscard]] bool color256() const { return m_color256; }

    [[nodiscard]] int  rows() const;   // terminal height
    [[nodiscard]] int  cols() const;   // terminal width
    // Body height available for table rows (total minus chrome: tab line,
    // column header, footer).
    [[nodiscard]] int  bodyHeight(bool notice) const;
    // Of the read-only panel painted last: how far it can scroll, and by how
    // much per page.
    [[nodiscard]] int  modalMaxScroll() const { return m_modalMaxScroll; }
    [[nodiscard]] int  modalPage() const { return m_modalPage; }

    // Input is read as raw bytes from stdin by the caller (main.cpp's
    // QSocketNotifier) and handed here via keys().feed(); next() then decodes
    // one key at a time from the buffer. This deliberately bypasses ncurses
    // wgetch() for input — wgetch + an external event loop is fragile across
    // curses implementations (it spins on EOF and, on FreeBSD ncursesw, fails
    // to consume bytes entirely). ncurses is used for OUTPUT only.
    [[nodiscard]] KeyDecoder &keys() { return *m_keys; }

    void render(const Frame &f);

private:
    void applyTheme();                 // (re)register colour pairs
    long attrFor(Role r) const;        // COLOR_PAIR | A_* for a role
    // Paint the row-spanning bandwidth gauge: fill the first `fraction` of
    // line `y` with the gauge tint (256-colour) or reverse-video (fallback).
    // Paint the row-spanning gauge fill on line `y`; `extra` is OR'd into the
    // fill cells' attributes (e.g. bold+underline for the cursor row, so the
    // gauge tint is preserved rather than replaced by a solid bar). Returns the
    // number of filled columns (0 when there's no traffic).
    int paintGauge(int y, int width, double fraction, Role role, long extra = 0) const;
    // Paint the modal panel (when f.modal.visible) centred over the body, with
    // the selected row highlighted and its help line below.
    void renderModal(const ModalPanel &m);

    bool  m_active   = false;
    bool  m_hasColor = false;
    bool  m_color256 = false;
    Theme m_theme    = builtinThemes().first();
    std::unique_ptr<KeyDecoder> m_keys;
    int   m_modalMaxScroll = 0;
    int   m_modalPage      = 1;
};

} // namespace qiftop::tui
