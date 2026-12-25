#pragma once

#include <QColor>

#include <algorithm>
#include <cmath>

namespace qiftop::ui {

// WCAG 2 relative luminance, 0 (black) to 1 (white).
inline double luminance(const QColor &c)
{
    const auto lin = [](double s) {
        return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * lin(c.redF()) + 0.7152 * lin(c.greenF()) + 0.0722 * lin(c.blueF());
}

inline double contrastRatio(const QColor &a, const QColor &b)
{
    const double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

// `fg` over `bg` when translucent.
inline QColor blended(const QColor &fg, const QColor &bg)
{
    const double a = fg.alphaF();
    const auto mix = [a](double f, double b) { return float(f * a + b * (1 - a)); };
    return QColor::fromRgbF(mix(fg.redF(), bg.redF()), mix(fg.greenF(), bg.greenF()),
                            mix(fg.blueF(), bg.blueF()));
}

// `fg`, moved towards black or white only as far as text on `bg` needs to be
// readable (WCAG AA, 4.5:1). One colour setting then works on light and dark
// themes.
inline QColor readable(const QColor &fg, const QColor &bg)
{
    const QColor from   = blended(fg, bg);
    const QColor target = luminance(bg) > 0.179 ? QColor(Qt::black) : QColor(Qt::white);
    QColor c = from;
    for (int step = 1; step <= 20 && contrastRatio(c, bg) < 4.5; ++step) {
        QColor t = target;
        t.setAlphaF(float(step) / 20);
        c = blended(t, from);
    }
    return c;
}

} // namespace qiftop::ui
