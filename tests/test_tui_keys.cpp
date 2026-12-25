#include <QtTest>

#include "tui/KeyDecoder.h"

using qiftop::tui::KeyDecoder;

class TestTuiKeys : public QObject {
    Q_OBJECT

    static QList<int> decode(const QByteArray &bytes, bool flush = true)
    {
        KeyDecoder d;
        d.feed(bytes.constData(), int(bytes.size()));
        QList<int> keys;
        for (int k; (k = d.next(flush)) != ERR;)
            keys << k;
        return keys;
    }

private slots:
    void sequences_data()
    {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<QList<int>>("keys");
        const auto row = [](const char *name, const char *bytes, QList<int> keys) {
            QTest::newRow(name) << QByteArray(bytes) << keys;
        };
        row("plain", "q/", {'q', '/'});
        row("arrows", "\x1b[A\x1bOB", {KEY_UP, KEY_DOWN});
        row("ctrl-arrow", "\x1b[1;5Cx", {KEY_RIGHT, 'x'});
        row("home-end", "\x1b[1~\x1b[4~\x1b[H\x1bOF\x1b[7~", {KEY_HOME, KEY_END, KEY_HOME, KEY_END, KEY_HOME});
        row("pages", "\x1b[5~\x1b[6;5~", {KEY_PPAGE, KEY_NPAGE});
        row("delete", "\x1b[3~q", {KEY_DC, 'q'});
        row("shift-tab", "\x1b[Z", {KEY_BTAB});
        row("f1 f2 xterm", "\x1bOP\x1bOQ", {KEY_F(1), KEY_F(2)});
        row("f1 f2 vt", "\x1b[11~\x1b[12~", {KEY_F(1), KEY_F(2)});
        row("f1 f2 console", "\x1b[[A\x1b[[B", {KEY_F(1), KEY_F(2)});
        // Nothing of an unknown sequence may be taken for typed keys.
        row("f5 insert focus", "\x1b[15~\x1b[2~\x1b[Ij", {'j'});
        row("mouse", "\x1b[<0;10;20Mq", {'q'});
        row("escape", "\x1b", {27});
        row("escape twice", "\x1b\x1b", {27, 27});
        row("escape then key", "\x1bq", {27, 'q'});
        row("cut off", "\x1b[1;\x1b[A", {KEY_UP});
    }
    void sequences()
    {
        QFETCH(QByteArray, bytes);
        QFETCH(QList<int>, keys);
        QCOMPARE(decode(bytes), keys);
    }

    // A sequence split over two reads is one key, not Escape plus letters.
    void splitSequence()
    {
        const QByteArray seq("\x1b[5~");
        for (int cut = 1; cut < seq.size(); ++cut) {
            KeyDecoder d;
            d.feed(seq.constData(), cut);
            QCOMPARE(d.next(), ERR);
            QVERIFY(d.pending());
            d.feed(seq.constData() + cut, int(seq.size()) - cut);
            QCOMPARE(d.next(), KEY_PPAGE);
            QVERIFY(!d.pending());
        }
    }

    void typedText()
    {
        KeyDecoder d;
        const QString typed = QStringLiteral("a\u00fc\u20ac\U0001F600");
        const QByteArray bytes = typed.toUtf8();
        QString got;
        for (const char b : bytes) {          // one byte per read
            d.feed(&b, 1);
            for (int k; (k = d.next()) != ERR;)
                got += KeyDecoder::text(k);
        }
        QCOMPARE(got, typed);
        QVERIFY(!d.pending());
    }

    void invalidUtf8IsDropped()
    {
        for (const char *bad : {"\xff", "\x80", "\xc3(", "\xed\xa0\x80", "\xc0\xaf"}) {
            KeyDecoder d;
            d.feed(bad, int(qstrlen(bad)));
            d.feed("x", 1);
            QString got;
            for (int k; (k = d.next()) != ERR;)
                got += KeyDecoder::text(k);
            QVERIFY(got == QLatin1String("x") || got == QLatin1String("(x"));
        }
        KeyDecoder d;
        d.feed("\xc3", 1);                    // cut off for good
        QCOMPARE(d.next(), ERR);
        QCOMPARE(d.next(true), ERR);
        QVERIFY(!d.pending());
        QVERIFY(KeyDecoder::text(KEY_UP).isEmpty());
        QVERIFY(KeyDecoder::text(27).isEmpty());
    }
};

QTEST_APPLESS_MAIN(TestTuiKeys)
#include "test_tui_keys.moc"
