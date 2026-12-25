// Unit tests for the GUI theme model (src/ui/GuiTheme.h). Pure data: builds
// QPalettes headlessly under QGuiApplication (offscreen). No window, no apply
// — applyGuiTheme()'s QApplication/style plumbing isn't exercised here.

#include <QSet>
#include <QtTest/QtTest>

#include "ui/Contrast.h"
#include "ui/GuiTheme.h"

using namespace qiftop::ui;

class TestGuiTheme : public QObject {
    Q_OBJECT

private slots:
    void shipsSystemFirstPlusNamedSet()
    {
        const auto themes = builtinGuiThemes();
        QVERIFY(themes.size() >= 4);
        // System is always first and is the only followSystem theme.
        QCOMPARE(themes.first().name, QStringLiteral("System"));
        QVERIFY(themes.first().followSystem);

        QStringList names;
        for (const auto &t : themes) names << t.name;
        QVERIFY(names.contains(QStringLiteral("Dark")));
        QVERIFY(names.contains(QStringLiteral("Light")));
        QVERIFY(names.contains(QStringLiteral("Nord")));
    }

    void onlySystemFollowsSystem()
    {
        const auto themes = builtinGuiThemes();
        int followCount = 0;
        for (const auto &t : themes) {
            if (t.followSystem) {
                ++followCount;
                QCOMPARE(t.name, QStringLiteral("System"));
            }
        }
        QCOMPARE(followCount, 1);
    }

    void lookupIsCaseInsensitive()
    {
        const auto themes = builtinGuiThemes();
        const int dark = guiThemeIndexByName(themes, QStringLiteral("dark"));
        QVERIFY(dark > 0);
        QCOMPARE(themes.at(dark).name, QStringLiteral("Dark"));

        QCOMPARE(guiThemeIndexByName(themes, QStringLiteral("SYSTEM")), 0);
        QCOMPARE(guiThemeIndexByName(themes, QStringLiteral("NoRd")),
                 guiThemeIndexByName(themes, QStringLiteral("Nord")));
    }

    void lookupUnknownReturnsMinusOne()
    {
        const auto themes = builtinGuiThemes();
        QCOMPARE(guiThemeIndexByName(themes, QStringLiteral("nonesuch")), -1);
        QCOMPARE(guiThemeIndexByName(themes, QString()), -1);
    }

    void namedThemesHaveValidDistinctAccents()
    {
        const auto themes = builtinGuiThemes();
        for (const auto &t : themes) {
            if (t.followSystem)
                continue;
            // Real themes carry valid, non-identical flow accents.
            QVERIFY2(t.flowSource.isValid(), qPrintable(t.name));
            QVERIFY2(t.flowDest.isValid(), qPrintable(t.name));
            QVERIFY2(t.flowSource != t.flowDest, qPrintable(t.name));

            // And a real palette: Base and WindowText must differ (otherwise
            // text would be invisible), and the palette must not be the
            // default-constructed one.
            const QColor base = t.palette.color(QPalette::Base);
            const QColor text = t.palette.color(QPalette::Text);
            QVERIFY2(base.isValid() && text.isValid(), qPrintable(t.name));
            QVERIFY2(base != text, qPrintable(t.name));
        }
    }

    void systemThemeLeavesAccentsForDelegateDefault()
    {
        // The System theme intentionally ships invalid accents — the delegate
        // detects this and keeps its luminance-derived dark/light defaults.
        const auto themes = builtinGuiThemes();
        QVERIFY(!themes.first().flowSource.isValid());
        QVERIFY(!themes.first().flowDest.isValid());
    }

    // One chip colour setting has to work on every theme.
    void readableColoursOnEveryTheme()
    {
        using namespace qiftop::ui;
        for (const auto &theme : builtinGuiThemes()) {
            const QColor base = theme.palette.color(QPalette::Base);
            for (const QColor &c : {QColor(0xB388FF), QColor(0x5FD0C0), QColor(0xA0A0A0),
                                    QColor(255, 255, 0), QColor(0, 0, 0, 128)})
                QVERIFY2(contrastRatio(readable(c, base), base) >= 4.5, qPrintable(theme.name));
        }
        // Already readable: left alone.
        QCOMPARE(readable(QColor(0x0B5FA5), Qt::white), QColor(0x0B5FA5));
    }

    void darkAndLightDifferInBaseLuminance()
    {
        const auto themes = builtinGuiThemes();
        const int di = guiThemeIndexByName(themes, QStringLiteral("Dark"));
        const int li = guiThemeIndexByName(themes, QStringLiteral("Light"));
        QVERIFY(di > 0 && li > 0);
        const int darkL  = themes.at(di).palette.color(QPalette::Base).lightness();
        const int lightL = themes.at(li).palette.color(QPalette::Base).lightness();
        QVERIFY(darkL < 128);
        QVERIFY(lightL >= 128);
    }

    // Text and accents can be read on the gauge bar of every theme.
    void gaugeIsReadable()
    {
        using namespace qiftop::ui;
        const QList<QColor> dark{{90, 90, 90}, {130, 110, 40}, {60, 130, 60}, {140, 60, 60}};
        const QList<QColor> light{{190, 190, 190}, {235, 215, 130}, {170, 220, 170}, {240, 180, 180}};
        for (const GuiTheme &t : builtinGuiThemes()) {
            if (t.followSystem) continue;
            const QColor base = t.palette.color(QPalette::Base);
            for (const QColor &hue : base.lightness() < 128 ? dark : light) {
                const QColor bar = gaugeFill(hue, base, t.palette.color(QPalette::Text));
                QVERIFY2(contrastRatio(bar, base) > 1.15, qPrintable(t.name));
                for (const QColor &c : {t.palette.color(QPalette::Text),
                                        t.palette.color(QPalette::PlaceholderText),
                                        t.flowSource, t.flowDest}) {
                    const QColor r = readable(c, bar);
                    QVERIFY2(contrastRatio(r, bar) >= 4.4, qPrintable(t.name));
                    QVERIFY2(contrastRatio(r, base) >= 4.4, qPrintable(t.name));
                }
            }
        }
    }
};

QTEST_MAIN(TestGuiTheme)
#include "test_gui_theme.moc"
