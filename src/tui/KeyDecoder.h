#pragma once

// Raw terminal bytes -> key codes. Pure: no curses calls, only its KEY_*
// constants, so the escape-sequence handling is unit-tested directly
// (tests/test_tui_keys.cpp).

#include <QByteArray>
#include <QList>
#include <QString>

// After Qt: curses defines lower-case macros.
#include "tui/Curses.h"

namespace qiftop::tui {

class KeyDecoder {
public:
    void feed(const char *data, int len)
    {
        if (data && len > 0)
            m_buf.append(data, len);
    }

    // True while an ESC that may still turn out to be the start of a sequence
    // is waiting. The caller decides how long to wait, then calls next(true).
    [[nodiscard]] bool pending() const { return !m_buf.isEmpty(); }

    // Next key, or ERR when there is none yet. Sequences for keys we don't use
    // are swallowed whole, so they can't be mistaken for typed characters.
    // `flush`: no more bytes are coming; a lone ESC is the Escape key.
    [[nodiscard]] int next(bool flush = false)
    {
        while (!m_buf.isEmpty()) {
            if (at(0) >= 0x80) {
                const int key = takeUtf8(flush);
                if (key != kSkip)
                    return key;
                continue;
            }
            if (at(0) != 27)
                return take(1, at(0));
            if (m_buf.size() == 1)
                return flush ? take(1, 27) : ERR;

            const int kind = at(1);
            if (kind != '[' && kind != 'O')
                return take(1, 27);          // Escape, then an ordinary key

            int end = 2;                     // index of the final byte
            if (kind == '[' && m_buf.size() > 2 && at(2) == '[')
                end = 3;                     // Linux console F1..F5: ESC [ [ A
            else
                while (end < m_buf.size() && at(end) >= 0x20 && at(end) <= 0x3f)
                    ++end;                   // parameters and intermediates
            if (end >= m_buf.size()) {
                if (!flush)
                    return ERR;              // the rest is still on its way
                if (m_buf.size() == 2)
                    return take(1, 27);      // Escape, then a typed '[' or 'O'
                m_buf.clear();
                return ERR;
            }
            if (at(end) < 0x40 || at(end) > 0x7e) {
                m_buf.remove(0, end);        // broken off by another sequence
                continue;
            }
            const int key = end == 3 && at(2) == '['
                ? (at(3) >= 'A' && at(3) <= 'E' ? KEY_F(at(3) - 'A' + 1) : ERR)
                : sequenceKey(at(end), m_buf.mid(2, end - 2));
            m_buf.remove(0, end + 1);
            if (key != ERR)
                return key;
        }
        return ERR;
    }

    // The text a key types; empty for keys that don't type anything.
    [[nodiscard]] static QString text(int key)
    {
        if (key >= 0x20 && key < 0x7f)
            return QString(QChar(key));
        if (key < kTextBase)
            return {};
        const char32_t cp = char32_t(key - kTextBase);
        return QChar::isPrint(cp) || QChar::isMark(cp) ? QString::fromUcs4(&cp, 1) : QString();
    }

private:
    // Characters beyond ASCII are reported above every curses KEY_* code.
    static constexpr int kTextBase = 0x1000000;
    static constexpr int kSkip     = -2;

    // One UTF-8 character. Invalid bytes are dropped; ERR: incomplete so far.
    int takeUtf8(bool flush)
    {
        const int lead = at(0);
        const int len  = lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : lead >= 0xc2 ? 2 : 1;
        int have = 1;
        while (have < len && have < m_buf.size() && (at(have) & 0xc0) == 0x80)
            ++have;
        if (have < len && have == m_buf.size() && !flush)
            return ERR;
        const QString s = QString::fromUtf8(m_buf.constData(), have);
        m_buf.remove(0, have);
        const auto ucs = s.toUcs4();
        if (len == 1 || have < len || ucs.size() != 1 || ucs.first() == 0xfffd)
            return kSkip;
        return kTextBase + int(ucs.first());
    }

    [[nodiscard]] int at(qsizetype i) const { return static_cast<unsigned char>(m_buf[i]); }
    int take(int n, int key) { m_buf.remove(0, n); return key; }

    // `params` may carry modifiers ("1;5" for Ctrl); only the key matters.
    static int sequenceKey(int final, const QByteArray &params)
    {
        switch (final) {
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
        case 'H': return KEY_HOME;
        case 'F': return KEY_END;
        case 'M': return params.isEmpty() ? KEY_ENTER : ERR; // keypad Enter
        case 'P': return KEY_F(1);
        case 'Q': return KEY_F(2);
        case 'Z': return KEY_BTAB;
        case '~': break;
        default:  return ERR;
        }
        const qsizetype semi = params.indexOf(';');
        switch ((semi < 0 ? params : params.left(semi)).toInt()) {
        case 1: case 7: return KEY_HOME;
        case 4: case 8: return KEY_END;
        case 3:  return KEY_DC;
        case 5:  return KEY_PPAGE;
        case 6:  return KEY_NPAGE;
        case 11: return KEY_F(1);
        case 12: return KEY_F(2);
        default: return ERR;
        }
    }

    QByteArray m_buf;
};

} // namespace qiftop::tui
