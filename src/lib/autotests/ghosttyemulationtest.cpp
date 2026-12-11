// SPDX-FileCopyrightText: 2026 Uri Herrera <uri_herrera@nxos.org>
// SPDX-License-Identifier: GPL-2.0-or-later

#include "GhosttyEmulation.h"
#include "History.h"
#include "HistorySearch.h"
#include "TerminalKeyState.h"
#include "Screen.h"
#include "ScreenWindow.h"
#include "TerminalCharacterDecoder.h"

#include <QTest>
#include <QSignalSpy>
#include <QTextCodec>
#include <tuple>

using namespace Konsole;

class GhosttyEmulationTest : public QObject
{
    Q_OBJECT

    static void feed(GhosttyEmulation &terminal, const QByteArray &bytes)
    {
        terminal.receiveData(bytes.constData(), bytes.size());
    }

    static QString text(GhosttyEmulation &terminal)
    {
        QString result;
        QTextStream stream(&result);
        PlainTextDecoder decoder;
        decoder.setTrailingWhitespace(false);
        decoder.begin(&stream);
        terminal.writeToStream(&decoder, 0, terminal.lineCount() - 1);
        decoder.end();
        return result;
    }

    static std::vector<Character> image(GhosttyEmulation &terminal)
    {
        const auto screen = terminal.createWindow()->screen();
        std::vector<Character> cells(screen->getLines() * screen->getColumns());
        screen->getImage(cells, cells.size(), screen->getHistLines(), screen->getHistLines() + screen->getLines() - 1);
        return cells;
    }

private Q_SLOTS:
    void initTestCase()
    {
        qputenv("KB_LAYOUT_DIR", TERMINAL_KEYBOARD_DIR);
    }

    void splitUtf8AndGraphemes()
    {
        GhosttyEmulation terminal;
        terminal.setCodec(QTextCodec::codecForName("UTF-8"));
        terminal.setImageSize(3, 12);
        const auto bytes = QString::fromUtf8("界😀é").toUtf8();
        for (const char byte : bytes)
            feed(terminal, QByteArray(1, byte));
        QVERIFY(text(terminal).contains(QString::fromUtf8("界😀é")));
        const auto cells = image(terminal);
        QCOMPARE(cells[0].character, QChar(u'界'));
        QCOMPARE(cells[1].character, QChar(0));
        QVERIFY(cells[2].rendition & RE_EXTENDED_CHAR);
    }

    void configuredCodec()
    {
        GhosttyEmulation terminal;
        terminal.setCodec(QTextCodec::codecForName("ISO-8859-1"));
        feed(terminal, QByteArray("caf\xe9"));
        QVERIFY(text(terminal).contains(QString::fromUtf8("café")));
    }

    void historyAcrossAlternateScreen()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(2, 16);
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "one\r\ntwo\r\nthree\033[?1049hALTERNATE\033[?1049lfour\r\nfive");
        const auto output = text(terminal);
        QVERIFY(output.contains("one"));
        QVERIFY(output.contains("two"));
        QVERIFY(output.contains("threefour"));
        QVERIFY(output.contains("five"));
        QVERIFY(!output.contains("ALTERNATE"));
        QVERIFY(terminal.lineCount() > terminal.imageSize().height());
    }

    void boundedAndFileHistory()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 12);
        terminal.setHistory(HistoryTypeBuffer(4));
        QByteArray output;
        for (int i = 0; i < 100; ++i)
            output += QByteArray::number(i) + "\r\n";
        feed(terminal, output);
        QCOMPARE(terminal.lineCount(), 7);
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, output);
        QCOMPARE(terminal.lineCount(), 107);
        terminal.clearHistory();
        QCOMPARE(terminal.lineCount(), 3);
        feed(terminal, "next\r\n");
        QVERIFY(!text(terminal).contains("98"));
    }

    void splitHistoryErase()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(2, 12);
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "one\r\ntwo\r\nthree");
        QVERIFY(terminal.lineCount() > 2);
        feed(terminal, "\033[3");
        feed(terminal, "J");
        QCOMPARE(terminal.lineCount(), 2);
        QVERIFY(text(terminal).contains("three"));
    }

    void resizePreservesHistory()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 12);
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "one\r\ntwo\r\nthree\r\nfour");
        terminal.setImageSize(2, 8);
        const auto output = text(terminal);
        for (const auto &line : {"one", "two", "three", "four"})
            QVERIFY2(output.contains(line), line);
        terminal.setImageSize(4, 16);
        QVERIFY(text(terminal).contains("one"));
    }

    void modesAndTerminalReplies()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 12);
        QByteArray reply;
        connect(&terminal, &Emulation::sendData, this, [&reply](const char *bytes, int size) { reply.append(bytes, size); });
        feed(terminal, "\033[?1000h\033[?1006h\033[?2004h\033[2;3H\033[6n");
        QVERIFY(terminal.programUsesMouse());
        QVERIFY(terminal.programBracketedPasteMode());
        QCOMPARE(reply, QByteArray("\033[2;3R"));
        reply.clear();
        terminal.sendMouseEvent(0, 3, 2, 0);
        QCOMPARE(reply, QByteArray("\033[<0;3;2M"));
        feed(terminal, "\033[?1000l\033[?2004l");
        QVERIFY(!terminal.programUsesMouse());
        QVERIFY(!terminal.programBracketedPasteMode());
    }

    void keyboardSchemesAndKitty()
    {
        GhosttyEmulation terminal;
        terminal.setKeyBindings(QString());
        QByteArray reply;
        connect(&terminal, &Emulation::sendData, this, [&reply](const char *bytes, int size) { reply.append(bytes, size); });
        QKeyEvent up(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
        terminal.sendKeyEvent(&up, false);
        QCOMPARE(reply, QByteArray("\033[A"));
        reply.clear();
        feed(terminal, "\033[?1h");
        terminal.sendKeyEvent(&up, false);
        QCOMPARE(reply, QByteArray("\033OA"));
        reply.clear();
        feed(terminal, "\033[>3u");
        QKeyEvent press(QEvent::KeyPress, Qt::Key_A, Qt::ControlModifier, "\x01");
        terminal.sendKeyEvent(&press, false);
        QVERIFY(reply.startsWith("\033[97;5"));
        reply.clear();
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_A, Qt::ControlModifier);
        terminal.sendKeyEvent(&release, false);
        QVERIFY(reply.contains(":3u"));
    }

    void colorsCursorTitleAndReset()
    {
        GhosttyEmulation terminal;
        QSignalSpy titles(&terminal, &Emulation::titleChanged);
        QSignalSpy bell(&terminal, &Emulation::stateSet);
        QSignalSpy cursor(&terminal, &Emulation::cursorChanged);
        feed(terminal, "\033]2;Title\007\033[1;4;38;2;12;34;56mX\033[6 q\007");
        const auto cells = image(terminal);
        QVERIFY(cells[0].rendition & RE_BOLD);
        QVERIFY(cells[0].rendition & RE_UNDERLINE);
        QCOMPARE(cells[0].foregroundColor, CharacterColor(COLOR_SPACE_RGB, 0x0c2238));
        QVERIFY(!titles.isEmpty());
        QVERIFY(!cursor.isEmpty());
        QVERIFY(!bell.isEmpty());
        terminal.reset();
        QVERIFY(!text(terminal).contains("X"));
        QVERIFY(!terminal.programUsesMouse());
    }

    void resetCancelsPartialSequence()
    {
        GhosttyEmulation terminal;
        feed(terminal, "\033]2;unfinished");
        terminal.reset();
        feed(terminal, "visible");
        QVERIFY(text(terminal).contains("visible"));
    }

    void clearWaitsForSequenceBoundary()
    {
        GhosttyEmulation terminal;
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "visible\033]2;unfinished");
        terminal.clearEntireScreen();
        feed(terminal, " title\007new output");
        const auto cells = image(terminal);
        QCOMPARE(cells[7].character, QChar(u'n'));
        QVERIFY(!text(terminal).contains("unfinished"));
    }

    void moreThanSixteenBitGraphemes()
    {
        ExtendedCharTable table;
        quint64 first = 0;
        for (uint32_t index = 0; index < 70000; ++index) {
            // Every sequence consists only of a base and combining marks.
            const ushort units[] = {u'a', ushort(0x300 + index % 112),
                                    ushort(0x300 + index / 112 % 112), ushort(0x300 + index / (112 * 112))};
            const auto identifier = table.createExtendedChar(units, 4);
            if (index == 0)
                first = identifier;
            QCOMPARE(identifier, quint64(index + 1));
            qsizetype length = 0;
            const auto stored = table.lookupExtendedChar(identifier, length);
            QCOMPARE(length, qsizetype(4));
            QVERIFY(std::equal(stored.begin(), stored.end(), std::begin(units)));
            QCOMPARE(table.createExtendedChar(units, 4), identifier);
        }
        qsizetype length = 0;
        QCOMPARE(table.lookupExtendedChar(first, length).front(), ushort(u'a'));
        Character left(u'a'), right(u'a');
        left.rendition = right.rendition = RE_EXTENDED_CHAR;
        left.charSequence = 1;
        right.charSequence = 65537;
        QVERIFY(left != right);
    }

    void historyPreservesWideGraphemeIdentifiers()
    {
        Character cell(u'a');
        cell.rendition = RE_EXTENDED_CHAR;
        cell.charSequence = quint64(1) << 40;
        const QVector<Character> line{cell};
        CompactHistoryScroll compact(2);
        compact.addCellsVector(line);
        compact.addLine(false);
        Character restored;
        compact.getCells(0, 0, 1, std::span(&restored, 1));
        QCOMPARE(restored.charSequence, cell.charSequence);
        QVERIFY(restored == cell);
        HistoryScrollFile file{QString()};
        file.addCellsVector(line);
        file.addLine(false);
        file.getCells(0, 0, 1, std::span(&restored, 1));
        QVERIFY(restored == cell);
    }

    void eraseHistoryRespectsActiveScreen()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(2, 12);
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "keep\r\none\r\ntwo");
        const int lines = terminal.lineCount();
        feed(terminal, "\033[?1049h\033[3J\033[?1049l");
        QCOMPARE(terminal.lineCount(), lines);
        QVERIFY(text(terminal).contains("keep"));
        // Parameter spelling and C0 controls do not change the ED3 operation.
        feed(terminal, QByteArray("\033[") + QByteArray(100, '0') + "\x01" "3J");
        QCOMPARE(terminal.lineCount(), 2);
        QVERIFY(!text(terminal).contains("keep"));
    }

    void modifyOtherKeysWithoutKitty()
    {
        GhosttyEmulation terminal;
        terminal.setKeyBindings(QString());
        QByteArray reply;
        connect(&terminal, &Emulation::sendData, this, [&reply](const char *bytes, int size) { reply.append(bytes, size); });
        feed(terminal, "\033[>4;2m");
        QKeyEvent key(QEvent::KeyPress, Qt::Key_I, Qt::ControlModifier, "\x09");
        terminal.sendKeyEvent(&key, false);
        QCOMPARE(reply, QByteArray("\033[27;5;105~"));
        reply.clear();
        feed(terminal, "\033[>4;0m");
        terminal.sendKeyEvent(&key, false);
        QCOMPARE(reply, QByteArray("\x09"));
    }

    void consumedPressesDoNotLeakReleases()
    {
        TerminalKeyState keys;
        QKeyEvent consumed(QEvent::KeyRelease, Qt::Key_PageUp, Qt::ShiftModifier);
        QVERIFY(!keys.release(&consumed));
        QKeyEvent press(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier, "a");
        keys.press(&press);
        QKeyEvent repeatRelease(QEvent::KeyRelease, Qt::Key_A, Qt::NoModifier, "a", true);
        QVERIFY(!keys.release(&repeatRelease));
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_A, Qt::NoModifier);
        QVERIFY(keys.release(&release));
        QVERIFY(!keys.release(&release));
        keys.press(&press);
        keys.clear();
        QVERIFY(!keys.release(&release));
    }

    void effectivePaletteAndProfileDefaults()
    {
        GhosttyEmulation terminal;
        QSignalSpy colors(&terminal, &GhosttyEmulation::colorsChanged);
        std::array<ColorEntry, TABLE_COLORS> table;
        for (auto &entry : table)
            entry.color = QColor(0, 0, 0);
        table[DEFAULT_FORE_COLOR].color = QColor(12, 34, 56);
        table[DEFAULT_BACK_COLOR].color = QColor(23, 45, 67);
        table[3].color = QColor(100, 20, 30);
        terminal.setColors(table);
        QCOMPARE(qvariant_cast<QColor>(colors.last().at(0)), QColor(12, 34, 56));
        QCOMPARE(qvariant_cast<QColor>(colors.last().at(1)), QColor(23, 45, 67));
        feed(terminal, "\033]4;1;#00ff00\007\033[31mX\033]4;200;#112233\007\033[38;5;200mY");
        const auto cells = image(terminal);
        const auto palette = qvariant_cast<QList<QColor>>(colors.last().at(2));
        QCOMPARE(palette[1], QColor(0, 255, 0));
        QCOMPARE(palette[200], QColor(0x11, 0x22, 0x33));
        // The display uses Ghostty's ANSI palette and full indexed palette.
        auto effective = table;
        for (int index = 0; index < 16; ++index)
            effective[2 + index % 8 + (index >= 8 ? BASE_COLORS : 0)].color = palette[index];
        QCOMPARE(cells[0].foregroundColor.color(effective, palette), QColor(0, 255, 0));
        QCOMPARE(cells[1].foregroundColor.color(effective, palette), QColor(0x11, 0x22, 0x33));
        feed(terminal, "\033]10;#ff0000\007");
        QCOMPARE(qvariant_cast<QColor>(colors.last().at(0)), QColor(255, 0, 0));
        table[DEFAULT_FORE_COLOR].color = QColor(1, 2, 3);
        terminal.setColors(table);
        QCOMPARE(qvariant_cast<QColor>(colors.last().at(0)), QColor(255, 0, 0));
        feed(terminal, "\033]110\007");
        QCOMPARE(qvariant_cast<QColor>(colors.last().at(0)), QColor(1, 2, 3));
    }

    void unicodeSearchReturnsCellCoordinates()
    {
        GhosttyEmulation terminal;
        terminal.setCodec(QTextCodec::codecForName("UTF-8"));
        terminal.setImageSize(3, 12);
        feed(terminal, QString::fromUtf8("é界X😀Y").toUtf8());
        QObject owner;
        for (const auto &[needle, column, endColumn] : {
                 std::tuple{QString("X"), 3, 3}, std::tuple{QString("Y"), 6, 6},
                 std::tuple{QString::fromUtf8("界"), 1, 2}, std::tuple{QString::fromUtf8("😀"), 4, 5}}) {
            auto search = new HistorySearch(&terminal, QRegExp(needle), true, 0, 0, &owner);
            QSignalSpy match(search, &HistorySearch::matchFound);
            search->search();
            QCOMPARE(match.size(), 1);
            QCOMPARE(match.first().at(0).toInt(), column);
            QCOMPARE(match.first().at(1).toInt(), 0);
            QCOMPARE(match.first().at(2).toInt(), endColumn);
        }
    }

    void synchronizedOutputHoldsPresentation()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(2, 12);
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "old");
        feed(terminal, "\033[?2026h");
        QSignalSpy frames(&terminal, &Emulation::outputChanged);
        feed(terminal, "\rnew\r\nline\r\nlast");
        QCOMPARE(image(terminal).front().character, QChar(u'o'));
        QTest::qWait(30);
        QCOMPARE(frames.size(), 0);
        feed(terminal, "\033[?2026l");
        QVERIFY(text(terminal).contains("new"));
        QVERIFY(text(terminal).contains("last"));
        feed(terminal, "\033[?2026h\rnext");
        QTRY_COMPARE(image(terminal)[12].character, QChar(u'n'));
    }

    void selectedHistorySurvivesOutput()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(2, 12);
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "one\r\ntwo\r\nthree");
        auto screen = terminal.createWindow()->screen();
        screen->setSelectionStart(0, 0, false);
        screen->setSelectionEnd(2, 0);
        QCOMPARE(screen->selectedText(false), QString("one"));
        feed(terminal, "\r\nfour\r\nfive");
        QCOMPARE(screen->selectedText(false), QString("one"));
    }
};

QTEST_GUILESS_MAIN(GhosttyEmulationTest)
#include "ghosttyemulationtest.moc"
