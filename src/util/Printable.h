#pragma once

#include <QChar>
#include <QString>

#include <utility>

// Process, container and host names are chosen by other users and machines.
// They can hold characters that act on the display instead of being shown.

namespace util {

// Escape sequences, newlines, text-direction overrides, …
inline bool isUnprintable(char32_t c)
{
    if (c >= 0x20 && c < 0x7f)
        return false;
    const auto cat = QChar::category(c);
    return cat == QChar::Other_Control || cat == QChar::Other_Format
        || cat == QChar::Other_Surrogate || cat == QChar::Separator_Line
        || cat == QChar::Separator_Paragraph;
}

// `s` with every such character shown as U+FFFD. Doesn't copy a clean string.
inline QString printable(QString s)
{
    for (qsizetype i = 0; i < s.size(); ++i) {
        const QChar c = std::as_const(s)[i];
        if (c.isHighSurrogate() && i + 1 < s.size() && std::as_const(s)[i + 1].isLowSurrogate()) {
            ++i;
            continue;
        }
        if (isUnprintable(c.unicode()))
            s[i] = QChar(QChar::ReplacementCharacter);
    }
    return s;
}

} // namespace util
