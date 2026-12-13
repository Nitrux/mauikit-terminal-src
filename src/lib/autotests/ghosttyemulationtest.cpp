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
#include <QBuffer>
#include <QSignalSpy>
#include <QTextCodec>
#include <tuple>
#include <algorithm>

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

    void mouseReportsRequireApplicationTracking()
    {
        GhosttyEmulation terminal;
        QByteArray reply;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int size) { reply.append(bytes, size); });
        const auto sendEvents = [&] {
            terminal.sendMouseEvent(0, 3, 2, 0);
            terminal.sendMouseEvent(0, 3, 2, 2);
            terminal.sendMouseEvent(0, 3, 2, 1);
            terminal.sendMouseEvent(4, 3, 2, 0);
        };
        sendEvents();
        QVERIFY(reply.isEmpty());
        // Selecting a wire format alone must never enable reporting.
        feed(terminal, "\033[?1006h");
        sendEvents();
        QVERIFY(reply.isEmpty());
        feed(terminal, "\033[?1000h");
        terminal.sendMouseEvent(0, 3, 2, 0);
        terminal.sendMouseEvent(0, 3, 2, 2);
        QCOMPARE(reply, QByteArray("\033[<0;3;2M\033[<0;3;2m"));
        reply.clear();
        // Applications can leave the encoding enabled after tracking stops.
        feed(terminal, "\033[?1000l");
        sendEvents();
        QVERIFY(reply.isEmpty());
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

    void richDecorationsSurviveHistory_data()
    {
        QTest::addColumn<bool>("fileBacked");
        QTest::newRow("compact") << false;
        QTest::newRow("file") << true;
    }

    void richDecorationsSurviveHistory()
    {
        QFETCH(bool, fileBacked);
        GhosttyEmulation terminal;
        terminal.setImageSize(2, 16);
        if (fileBacked)
            terminal.setHistory(HistoryTypeFile());
        else
            terminal.setHistory(CompactHistoryType(16));
        for (int style = 1; style <= 5; ++style)
            feed(terminal, "\033[4:" + QByteArray::number(style) + ";58:2::20:40:60;9;53mX");
        auto check = [](const auto &cells) {
            for (int i = 0; i < 5; ++i) {
                QCOMPARE(cells[i].underlineStyle, quint8(i + 1));
                QVERIFY(cells[i].rendition & RE_STRIKEOUT);
                QVERIFY(cells[i].rendition & RE_OVERLINE);
                QCOMPARE(cells[i].underlineColor, CharacterColor(COLOR_SPACE_RGB, 0x14283c));
            }
        };
        check(image(terminal));
        feed(terminal, "\033[0m\r\none\r\ntwo");
        auto screen = terminal.createWindow()->screen();
        std::vector<Character> stored(16);
        screen->getImage(stored, stored.size(), 0, 0);
        check(stored);
        terminal.setImageSize(3, 20);
        stored.resize(20);
        screen->getImage(stored, stored.size(), 0, 0);
        check(stored);
    }

    void explicitBackgroundsSurviveHistory_data()
    {
        QTest::addColumn<bool>("fileBacked");
        QTest::newRow("compact") << false;
        QTest::newRow("file") << true;
    }

    void explicitBackgroundsSurviveHistory()
    {
        QFETCH(bool, fileBacked);
        GhosttyEmulation terminal;
        terminal.setImageSize(2, 8);
        if (fileBacked)
            terminal.setHistory(HistoryTypeFile());
        else
            terminal.setHistory(CompactHistoryType(8));
        feed(terminal, "\033[48;2;0;0;0mX\033[49mY");
        const auto cells = image(terminal);
        QVERIFY(cells[0].backgroundExplicit);
        QVERIFY(!cells[1].backgroundExplicit);
        feed(terminal, "\r\none\r\ntwo");
        auto screen = terminal.createWindow()->screen();
        std::vector<Character> archived(8);
        screen->getImage(archived, archived.size(), 0, 0);
        QVERIFY(archived[0].backgroundExplicit);
        QVERIFY(!archived[1].backgroundExplicit);
    }

    void repeatedImagePlacementsSharePixels()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(8, 20);
        terminal.setCellSize(QSize(8, 16));
        QByteArray commands("\033_Ga=t,f=32,s=1,v=1,i=51;/wAA/w==\033\\");
        for (int placement = 1; placement <= 8; ++placement)
            commands += "\033_Ga=p,i=51,p=" + QByteArray::number(placement) + ",c=1,r=1,C=1;\033\\";
        feed(terminal, commands);
        QCOMPARE(terminal.inlineImages().size(), 8);
        const auto allocation = terminal.inlineImages().front().pixels.cacheKey();
        for (const auto &placement : terminal.inlineImages())
            QCOMPARE(placement.pixels.cacheKey(), allocation);
    }

    void archivedImageLifecycle_data()
    {
        QTest::addColumn<QByteArray>("deletion");
        QTest::newRow("placement") << QByteArray("\033_Ga=d,d=i,i=21,p=1;\033\\");
        QTest::newRow("image") << QByteArray("\033_Ga=d,d=I,i=21;\033\\");
        QTest::newRow("range") << QByteArray("\033_Ga=d,d=r,x=20,y=22;\033\\");
        QTest::newRow("z") << QByteArray("\033_Ga=d,d=z,z=4;\033\\");
        QTest::newRow("column") << QByteArray("\033_Ga=d,d=x,x=1;\033\\");
    }

    void archivedImageLifecycle()
    {
        QFETCH(QByteArray, deletion);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=21,p=1,c=1,r=1,C=1,z=4;/wAA/w==\033\\");
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QVERIFY(terminal.inlineImages().front().line < terminal.imageHistoryLines());
        // The observer must also work when a command crosses PTY reads.
        for (char byte : deletion)
            feed(terminal, QByteArray(1, byte));
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void archivedRelativePlacementsFollowTheirRoot()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        // All commands share one PTY read. Capture the root before later bytes
        // scroll it away, including descendants whose own rows are still live.
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=62,p=2,P=61,Q=1,V=1,C=1;AAD//w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=63,p=3,P=62,Q=2,H=1,C=1;AP8A/w==\033\\"
                       "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 3);
        const auto &pictures = terminal.inlineImages();
        const auto root = std::find_if(pictures.cbegin(), pictures.cend(), [](const auto &image) { return image.id == 61; });
        const auto child = std::find_if(pictures.cbegin(), pictures.cend(), [](const auto &image) { return image.id == 62; });
        QVERIFY(root != pictures.cend());
        QVERIFY(child != pictures.cend());
        QVERIFY(root->line < terminal.imageHistoryLines());
        QVERIFY(child->line >= terminal.imageHistoryLines());
        QCOMPARE(child->parent.image, quint32(61));
        QCOMPARE(child->parent.placement, quint32(1));
        QVERIFY(!child->parent.anonymous);
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void archivedRelativePlacementAddressing_data()
    {
        QTest::addColumn<QByteArray>("command");
        QTest::newRow("numbered-display") << QByteArray(
            "\033_Ga=t,f=32,s=1,v=1,I=602;AAD//w==\033\\"
            "\033_Ga=p,I=602,p=2,P=61,Q=1,V=1,C=1;\033\\");
        QTest::newRow("numbered-anonymous-display") << QByteArray(
            "\033_Ga=t,f=32,s=1,v=1,I=602;AAD//w==\033\\"
            "\033_Ga=p,I=602,P=61,Q=1,V=1,C=1;\033\\");
        QTest::newRow("automatic-anonymous-image-id") << QByteArray(
            "\033_Ga=T,f=32,s=1,v=1,P=61,Q=1,V=1,C=1;AAD//w==\033\\");
        QTest::newRow("automatic-image-id") << QByteArray(
            "\033_Ga=T,f=32,s=1,v=1,p=2,P=61,Q=1,V=1,C=1;AAD//w==\033\\");
        QTest::newRow("automatic-numbered-image-id") << QByteArray(
            "\033_Ga=T,f=32,s=1,v=1,I=602,p=2,P=61,Q=1,V=1,C=1;AAD//w==\033\\");
    }

    void archivedRelativePlacementAddressing()
    {
        QFETCH(QByteArray, command);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, QByteArray("\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1;/wAA/w==\033\\")
                       + command + "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 2);
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id != 61; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->parent.image, quint32(61));
        QCOMPARE(child->parent.placement, quint32(1));
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void anonymousRelativePlacementsHaveSeparateParents()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=64,p=1,C=1;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=65,p=1,C=1;/wAA/w==\033\\"
                       "\033_Ga=t,f=32,s=1,v=1,i=62;AAD//w==\033\\"
                       "\033_Ga=p,i=62,P=61,Q=1,V=1,C=1;\033\\"
                       "\033_Ga=p,i=62,P=64,Q=1,V=1,C=1;\033\\"
                       "\033_Ga=p,i=62,p=1,P=65,Q=1,V=1,C=1;\033\\"
                       "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 6);
        QVector<TerminalImage> children;
        for (const auto &image : terminal.inlineImages()) {
            if (image.id == 62 && !image.placement)
                children.append(image);
        }
        QCOMPARE(children.size(), 2);
        QCOMPARE(children[0].placement, quint32(0));
        QCOMPARE(children[1].placement, quint32(0));
        QVERIFY(children[0].storagePlacement != children[1].storagePlacement);
        QVERIFY(children[0].parent != children[1].parent);
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QCOMPARE(terminal.inlineImages().size(), 4);
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 62 && !image.placement; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->parent.image, quint32(64));
        feed(terminal, "\033_Ga=d,d=i,i=64,p=1;\033\\");
        QCOMPARE(terminal.inlineImages().size(), 2);
        const auto explicitChild = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 62; });
        QVERIFY(explicitChild != terminal.inlineImages().cend());
        QCOMPARE(explicitChild->placement, quint32(1));
        QCOMPARE(explicitChild->parent.image, quint32(65));
        feed(terminal, "\033_Ga=d,d=i,i=65,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void omittedParentPlacementUsesSurvivingStorage_data()
    {
        QTest::addColumn<bool>("anonymous");
        QTest::newRow("explicit-parent") << false;
        QTest::newRow("anonymous-parent") << true;
    }

    void omittedParentPlacementUsesSurvivingStorage()
    {
        QFETCH(bool, anonymous);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1;/wAA/w==\033\\"
                       "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QVERIFY(terminal.inlineImages().front().line < terminal.imageHistoryLines());
        feed(terminal, anonymous ? "\033_Ga=p,i=61,C=1;\033\\" : "\033_Ga=p,i=61,p=2,C=1;\033\\");
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=62,p=1,P=61,C=1;AAD//w==\033\\");
        QCOMPARE(terminal.inlineImages().size(), 3);
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 62; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->parent.image, quint32(61));
        QCOMPARE(child->parent.anonymous, anonymous);
        if (!anonymous)
            QCOMPARE(child->parent.placement, quint32(2));
        feed(terminal, "\r\nfour\r\nfive\r\nsix");
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QCOMPARE(terminal.inlineImages().size(), 2);
        feed(terminal, anonymous ? "\033_Ga=d,d=i,i=61;\033\\" : "\033_Ga=d,d=i,i=61,p=2;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void anonymousPlacementRelativeToVirtualParent_data()
    {
        QTest::addColumn<bool>("anonymousParent");
        QTest::addColumn<bool>("defaultPlaceholder");
        QTest::newRow("explicit-placeholder") << false << false;
        QTest::newRow("default-placeholder-explicit-parent") << false << true;
        QTest::newRow("default-placeholder-anonymous-parent") << true << true;
    }

    void anonymousPlacementRelativeToVirtualParent()
    {
        QFETCH(bool, anonymousParent);
        QFETCH(bool, defaultPlaceholder);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        feed(terminal, "\033[?2027h"
                       "\033_Ga=T,f=32,s=1,v=1,i=90,C=1,q=2;/wAA/w==\033\\");
        feed(terminal, QByteArray("\033_Ga=T,f=32,s=1,v=1,i=61,U=1,c=1,r=1,q=2")
                       + (anonymousParent ? "" : ",p=1") + ";/wAA/w==\033\\");
        feed(terminal, QByteArray("\033_Ga=T,f=32,s=1,v=1,i=62,P=61,H=1,C=1,q=2")
                       + (anonymousParent ? "" : ",Q=1") + ";AAD//w==\033\\");
        feed(terminal, "\033[38;2;0;0;61m");
        feed(terminal, defaultPlaceholder ? "\033[59m" : "\033[58;2;0;0;1m");
        const char32_t placeholder[] = {0x10eeee, 0x0305, 0x0305};
        feed(terminal, QString::fromUcs4(placeholder, 3).toUtf8());
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 62; });
        QVERIFY(child != terminal.inlineImages().cend());
        QVERIFY(child->placementResolved);
        QCOMPARE(child->placement, quint32(0));
        QVERIFY(child->storagePlacement != 0); // ID zero was used by image 90.
        QCOMPARE(child->parent.image, quint32(61));
        QCOMPARE(child->parent.anonymous, anonymousParent);
        QCOMPARE(child->parent.placement, quint32(1));
        QCOMPARE(child->column, 1);
        const auto parent = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 61; });
        QVERIFY(parent != terminal.inlineImages().cend());
        QVERIFY(parent->placementResolved);
        QCOMPARE(parent->storagePlacementAnonymous, anonymousParent);
        QCOMPARE(parent->placement, defaultPlaceholder ? quint32(0) : quint32(1));
        feed(terminal, anonymousParent ? "\033_Ga=d,d=i,i=61;\033\\" : "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QVERIFY(std::none_of(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 62; }));
    }

    void virtualPlaceholderRunsSurviveHistory_data()
    {
        QTest::addColumn<bool>("anonymous");
        QTest::newRow("default-placeholder-explicit-target") << false;
        QTest::newRow("anonymous-target-multiple-runs") << true;
    }

    void virtualPlaceholderRunsSurviveHistory()
    {
        QFETCH(bool, anonymous);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "\033[?2027h"
                       "\033_Ga=T,f=32,s=1,v=1,i=90,C=1,q=2;/wAA/w==\033\\");
        feed(terminal, QByteArray("\033_Ga=T,f=32,s=1,v=2,i=61,U=1,c=1,r=2,q=2")
                       + (anonymous ? "" : ",p=1") + ";/wAA/wAA//8=\033\\");
        feed(terminal, "\033[38;2;0;0;61m\033[59m");
        const char32_t first[] = {0x10eeee, 0x0305, 0x0305};
        const char32_t second[] = {0x10eeee, 0x030d, 0x0305};
        feed(terminal, QString::fromUcs4(first, 3).toUtf8());
        feed(terminal, "\033[2;1H");
        feed(terminal, QString::fromUcs4(second, 3).toUtf8());
        QVector<TerminalImage> runs;
        for (const auto &image : terminal.inlineImages()) {
            if (image.id == 61)
                runs.append(image);
        }
        QCOMPARE(runs.size(), 2);
        for (const auto &run : runs) {
            QVERIFY(run.placementResolved);
            QCOMPARE(run.placement, quint32(0));
            QCOMPARE(run.storagePlacement, quint32(1));
            QCOMPARE(run.storagePlacementAnonymous, anonymous);
        }
        QVERIFY(runs[0].source != runs[1].source);
        feed(terminal, "\033[3;1H\r\none\r\ntwo\r\nthree");
        QCOMPARE(std::count_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 61; }), 2);
        for (const auto &image : terminal.inlineImages()) {
            if (image.id == 61)
                QVERIFY(image.line < terminal.imageHistoryLines());
        }
        feed(terminal, anonymous ? "\033_Ga=d,d=i,i=61;\033\\" : "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QVERIFY(std::none_of(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 61; }));
    }

    void quietChunkFailureDoesNotAffectNextPlacement_data()
    {
        QTest::addColumn<QByteArray>("identifier");
        QTest::newRow("explicit-id") << QByteArray(",i=62");
        QTest::newRow("numbered-id") << QByteArray(",I=602");
        QTest::newRow("automatic-id") << QByteArray();
    }

    void quietChunkFailureDoesNotAffectNextPlacement()
    {
        QFETCH(QByteArray, identifier);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        QByteArray replies;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { replies.append(bytes, length); });
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1,q=2;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=64,p=1,C=1,q=2;/wAA/w==\033\\");
        feed(terminal, "\033_Ga=T,f=32,s=2,v=1,p=2,P=61,Q=1,V=1,C=1,m=1,q=2"
                       + identifier + ";/wAA\033\\");
        // Both chunks are valid Base64, but together contain only four of
        // the eight bytes required by the image. q=2 hides the final error.
        feed(terminal, "\033_Gm=0;AA==\033\\");
        QCOMPARE(terminal.inlineImages().size(), 2);
        QVERIFY(replies.isEmpty());
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=63,p=3,P=64,Q=1,V=1,C=1;AAD//w==\033\\");
        QCOMPARE(replies, QByteArray("\033_Gi=63,p=3;OK\033\\"));
        QCOMPARE(terminal.inlineImages().size(), 3);
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 63; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->parent.image, quint32(64));
        QCOMPARE(child->placement, quint32(3));
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 3);
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QCOMPARE(terminal.inlineImages().size(), 2);
        feed(terminal, "\033_Ga=d,d=i,i=64,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void relativePlacementDeletionMatchesGhostty_data()
    {
        QTest::addColumn<QByteArray>("deletion");
        QTest::addColumn<bool>("deletesChild");
        QTest::newRow("column") << QByteArray("\033_Ga=d,d=x,x=3;\033\\") << false;
        QTest::newRow("row") << QByteArray("\033_Ga=d,d=y,y=2;\033\\") << false;
        QTest::newRow("cell") << QByteArray("\033_Ga=d,d=p,x=3,y=2;\033\\") << false;
        QTest::newRow("cell-with-z") << QByteArray("\033_Ga=d,d=q,x=3,y=2,z=4;\033\\") << false;
        QTest::newRow("cursor") << QByteArray("\033[2;3H\033_Ga=d,d=c;\033\\") << false;
        QTest::newRow("z") << QByteArray("\033_Ga=d,d=z,z=4;\033\\") << true;
    }

    void relativePlacementDeletionMatchesGhostty()
    {
        QFETCH(QByteArray, deletion);
        QFETCH(bool, deletesChild);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=60,p=1,C=1,z=1;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,P=60,Q=1,H=2,V=1,C=1,z=4;AAD//w==\033\\");
        feed(terminal, deletion);
        QCOMPARE(terminal.inlineImages().size(), deletesChild ? 1 : 2);
        if (!deletesChild) {
            const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 61; });
            QVERIFY(child != terminal.inlineImages().cend());
            QCOMPARE(child->parent.image, quint32(60));
        }
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), deletesChild ? 1 : 2);
        feed(terminal, "\033_Ga=d,d=i,i=60,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void chunkedRelativePlacement_data()
    {
        QTest::addColumn<int>("quiet");
        QTest::addColumn<bool>("numbered");
        QTest::addColumn<QByteArray>("more");
        QTest::addColumn<bool>("implicit");
        QTest::newRow("normal") << 0 << false << QByteArray("1") << false;
        QTest::newRow("errors-only") << 1 << false << QByteArray("1") << false;
        QTest::newRow("silent") << 2 << false << QByteArray("1") << false;
        QTest::newRow("numbered-normal") << 0 << true << QByteArray("1") << false;
        QTest::newRow("numbered-errors-only") << 1 << true << QByteArray("1") << false;
        QTest::newRow("numbered-silent") << 2 << true << QByteArray("1") << false;
        QTest::newRow("positive-chunk-flag") << 0 << false << QByteArray("2") << false;
        QTest::newRow("positive-chunk-flag-silent") << 2 << true << QByteArray("2") << false;
        QTest::newRow("maximum-chunk-flag-silent") << 2 << true << QByteArray("4294967295") << false;
        QTest::newRow("automatic-normal") << 0 << false << QByteArray("1") << true;
        QTest::newRow("automatic-errors-only") << 1 << false << QByteArray("1") << true;
        QTest::newRow("automatic-silent") << 2 << false << QByteArray("1") << true;
    }

    void chunkedRelativePlacement()
    {
        QFETCH(int, quiet);
        QFETCH(bool, numbered);
        QFETCH(QByteArray, more);
        QFETCH(bool, implicit);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        QByteArray replies;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { replies.append(bytes, length); });
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1,q=2;/wAA/w==\033\\");
        QVERIFY(replies.isEmpty());
        feed(terminal, QByteArray("\033_Ga=T,f=32,s=2,v=1") + (implicit ? "" : numbered ? ",I=602" : ",i=62")
                       + ",p=2,P=61,Q=1,V=1,C=1,m=" + more + ",q=" + QByteArray::number(quiet) + ";/wAA\033\\");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QVERIFY(replies.isEmpty());
        feed(terminal, "\033_Gm=" + more + ";/wAA\033\\");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QVERIFY(replies.isEmpty());
        // Continuation headers omit the action, identifiers and parent fields.
        for (char byte : QByteArray("\033_Gm=0;//8=\033\\"))
            feed(terminal, QByteArray(1, byte));
        QCOMPARE(terminal.inlineImages().size(), 2);
        const auto placed = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id != 61; });
        QVERIFY(placed != terminal.inlineImages().cend());
        const quint32 childId = placed->id;
        if (!quiet && !implicit)
            QCOMPARE(replies, "\033_Gi=" + QByteArray::number(childId) + (numbered ? ",I=602" : "") + ",p=2;OK\033\\");
        else
            QVERIFY(replies.isEmpty());
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 2);
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [&](const auto &image) { return image.id == childId; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->parent.image, quint32(61));
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void numberedPlacementsUseTransmissionOrder_data()
    {
        QTest::addColumn<int>("quiet");
        QTest::newRow("normal") << 0;
        QTest::newRow("errors-only") << 1;
        QTest::newRow("silent") << 2;
        QTest::newRow("q-three") << 3;
        QTest::newRow("q-255") << 255;
    }

    void numberedPlacementsUseTransmissionOrder()
    {
        QFETCH(int, quiet);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        QByteArray replies;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { replies.append(bytes, length); });
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1,q=2;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=64,p=1,C=1,q=2;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=65,p=1,C=1,q=2;/wAA/w==\033\\"
                       "\033_Ga=t,f=32,s=1,v=1,I=602;AAD//w==\033\\");
        QVERIFY(replies.startsWith("\033_Gi="));
        const quint32 olderId = replies.sliced(5).split(',').front().toUInt();
        QVERIFY(olderId);
        replies.clear();
        const QByteArray q = ",q=" + QByteArray::number(quiet);
        feed(terminal, "\033_Ga=t,f=32,s=1,v=1,I=602" + q + ";AP8A/w==\033\\");
        feed(terminal, "\033_Ga=p,I=602,p=1,P=61,Q=1,V=1,C=1" + q + ";\033\\");
        const auto newest = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.number == 602; });
        QVERIFY(newest != terminal.inlineImages().cend());
        const quint32 newestId = newest->id;
        QVERIFY(newestId != olderId);
        // First-display order is B, A; transmission order remains A, B.
        feed(terminal, "\033_Ga=p,i=" + QByteArray::number(olderId) + ",p=1,P=64,Q=1,V=1,C=1" + q + ";\033\\");
        feed(terminal, "\033_Ga=p,I=602,p=1,P=65,Q=1,V=1,C=1" + q + ";\033\\");
        QCOMPARE(terminal.inlineImages().size(), 5);
        for (const auto &image : terminal.inlineImages()) {
            if (image.id == olderId) QCOMPARE(image.parent.image, quint32(64));
            if (image.id == newestId) QCOMPARE(image.parent.image, quint32(65));
        }
        if (quiet)
            QVERIFY(replies.isEmpty());
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        feed(terminal, "\033_Ga=d,d=n,I=602,p=1;\033\\");
        QCOMPARE(terminal.inlineImages().size(), 4);
        QVERIFY(std::none_of(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [&](const auto &image) { return image.id == newestId; }));
        QVERIFY(std::any_of(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [&](const auto &image) { return image.id == olderId; }));
        feed(terminal, "\033_Ga=d,d=i,i=64,p=1;\033\\");
        QCOMPARE(terminal.inlineImages().size(), 2);
    }

    void rejectedChunkHeadersKeepPendingTransfer_data()
    {
        QTest::addColumn<QByteArray>("rejectedHeader");
        QTest::newRow("compression") << QByteArray("m=0,o=x");
        QTest::newRow("medium") << QByteArray("m=0,t=x");
        QTest::newRow("numeric-field") << QByteArray("m=0,s=bad");
    }

    void rejectedChunkHeadersKeepPendingTransfer()
    {
        QFETCH(QByteArray, rejectedHeader);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        QByteArray replies;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { replies.append(bytes, length); });
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1,q=2;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=2,v=1,I=602,p=2,P=61,Q=1,V=1,C=1,m=1,q=2;/wAA\033\\");
        // The bytes are valid Base64, but this header is rejected before
        // Ghostty executes a continuation. Neither side may retire the load.
        feed(terminal, "\033_G" + rejectedHeader + ";/wAA//8=\033\\");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QVERIFY(replies.isEmpty());
        for (char byte : QByteArray("\033_Gm=0;/wAA//8=\033\\"))
            feed(terminal, QByteArray(1, byte));
        QCOMPARE(terminal.inlineImages().size(), 2);
        QVERIFY(replies.isEmpty()); // The initiating q=2 still applies.
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.number == 602; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->parent.image, quint32(61));
        QCOMPARE(child->placement, quint32(2));
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 2);
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void numberedSilentValuesRetainHistoryDeletion_data()
    {
        QTest::addColumn<QByteArray>("quiet");
        QTest::newRow("q-two") << QByteArray("2");
        QTest::newRow("q-three") << QByteArray("3");
        QTest::newRow("q-255") << QByteArray("255");
        QTest::newRow("q-uint32-max") << QByteArray("4294967295");
    }

    void numberedSilentValuesRetainHistoryDeletion()
    {
        QFETCH(QByteArray, quiet);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        QByteArray replies;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { replies.append(bytes, length); });
        feed(terminal, "\033_Ga=t,f=32,s=1,v=1,I=602,q=" + quiet + ";/wAA/w==\033\\");
        feed(terminal, "\033_Ga=p,I=602,p=1,C=1,q=" + quiet + ";\033\\");
        feed(terminal, "\033_Ga=p,I=999,p=1,q=" + quiet + ";\033\\");
        QVERIFY(replies.isEmpty()); // Successes and errors are both silent.
        QCOMPARE(terminal.inlineImages().size(), 1);
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QVERIFY(terminal.inlineImages().front().line < terminal.imageHistoryLines());
        feed(terminal, "\033_Ga=d,d=n,I=602,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void numberedQuietRepliesMatchGhostty_data()
    {
        QTest::addColumn<QByteArray>("commands");
        QTest::newRow("quiet-success-and-error") << QByteArray(
            "\033_Ga=t,f=32,s=1,v=1,I=602,q=1;/wAA/w==\033\\"
            "\033_Ga=p,I=602,p=1,C=1,q=2\033\\"
            "\033_Ga=p,I=999,p=1,q=1;\033\\"
            "\033_Ga=p,I=999,p=1,q=2;\033\\");
        QTest::newRow("chunk-quiet-inheritance") << QByteArray(
            "\033_Ga=T,f=32,s=2,v=1,I=602,p=1,C=1,m=1,q=2;/wAA\033\\"
            "\033_Gm=1,q=1;/wAA\033\\"
            "\033_Gm=0;//8=\033\\");
        QTest::newRow("rejected-chunk-keeps-quiet") << QByteArray(
            "\033_Ga=T,f=32,s=2,v=1,I=602,p=1,C=1,m=1,q=2;/wAA\033\\"
            "\033_Gm=1,q=1;!!!!\033\\"
            "\033_Gm=0;/wAA//8=\033\\");
        QTest::newRow("failed-final-then-new-transmission") << QByteArray(
            "\033_Ga=T,f=32,s=2,v=1,I=602,p=1,C=1,m=1,q=2;/wAA\033\\"
            "\033_Gm=0;AA==\033\\"
            "\033_Ga=t,f=32,s=1,v=1,I=603;/wAA/w==\033\\");
        QTest::newRow("invalid-quiet-fields") << QByteArray(
            "\033_Ga=t,f=32,s=1,v=1,I=602,q=+1;/wAA/w==\033\\"
            "\033_Ga=t,f=32,s=1,v=1,I=603,q=x,q=2;/wAA/w==\033\\");
        QTest::newRow("rejected-header-keeps-quiet-and-load") << QByteArray(
            "\033_Ga=T,f=32,s=2,v=1,I=602,p=1,C=1,m=1,q=2;/wAA\033\\"
            "\033_Gm=0,o=x;/wAA//8=\033\\"
            "\033_Gm=0;/wAA//8=\033\\");
        QTest::newRow("noncanonical-flags") << QByteArray(
            "\033_Ga=T,f=32,s=2,v=1,I=602,p=1,C=1,m=2,q=3;/wAA\033\\"
            "\033_Gm=0;/wAA//8=\033\\"
            "\033_Ga=p,I=999,p=1,q=4294967295;\033\\");
        QTest::newRow("rejected-final-header") << QByteArray(
            "\033_Ga=T,f=32,s=2,v=1,I=602,p=1,C=1,m=1,q=2;/wAA\033\\"
            "\033_Gm=0,o=x;/wAA//8=\033\\"
            "\033_Gm=0;/wAA//8=\033\\");
        QTest::newRow("positive-flags") << QByteArray(
            "\033_Ga=T,f=32,s=2,v=1,I=602,p=1,C=1,m=2,q=3;/wAA\033\\"
            "\033_Gm=0;/wAA//8=\033\\");
        QTest::newRow("quiet-first-chunk-rejected-before-loading") << QByteArray(
            "\033_Ga=T,f=32,s=1,v=1,i=64,p=1,C=1,q=2;/wAA/w==\033\\"
            "\033_Ga=T,f=999,s=1,v=1,i=62,p=2,P=61,Q=1,m=1,q=2;/wAA\033\\"
            "\033_Ga=T,f=32,s=1,v=1,i=63,p=3,P=64,Q=1,V=1,C=1;AAD//w==\033\\");
        QTest::newRow("id-less-first-chunk-rejected-before-loading") << QByteArray(
            "\033_Ga=T,f=32,s=1,v=1,i=64,p=1,C=1,q=2;/wAA/w==\033\\"
            "\033_Ga=T,f=999,s=1,v=1,p=2,P=61,Q=1,m=1,q=2;/wAA\033\\"
            "\033_Ga=T,f=32,s=1,v=1,i=63,p=3,P=64,Q=1,V=1,C=1;AAD//w==\033\\");
        QTest::newRow("id-less-first-chunk-parser-rejection") << QByteArray(
            "\033_Ga=T,f=32,s=1,v=1,i=64,p=1,C=1,q=2;/wAA/w==\033\\"
            "\033_Ga=T,f=32,s=1,v=1,p=2,P=61,Q=1,m=1,q=2;!!!!\033\\"
            "\033_Ga=T,f=32,s=1,v=1,i=63,p=3,P=64,Q=1,V=1,C=1;AAD//w==\033\\");
        QTest::newRow("quiet-transmission-error") << QByteArray(
            "\033_Ga=t,f=32,s=2,v=1,I=602,q=1;/wAA/w==\033\\");
    }

    void numberedQuietRepliesMatchGhostty()
    {
        QFETCH(QByteArray, commands);
        GhosttyTerminal oracle = nullptr;
        QByteArray expected;
        QCOMPARE(ghostty_terminal_new(nullptr, &oracle, 8, 3), GHOSTTY_SUCCESS);
        QCOMPARE(ghostty_terminal_resize(oracle, 8, 3, 8, 16), GHOSTTY_SUCCESS);
        QCOMPARE(ghostty_terminal_set(oracle, GHOSTTY_TERMINAL_OPT_USERDATA, &expected), GHOSTTY_SUCCESS);
        const auto reply = +[](GhosttyTerminal, void *context, const uint8_t *bytes, size_t length) {
            static_cast<QByteArray *>(context)->append(reinterpret_cast<const char *>(bytes), qsizetype(length));
        };
        QCOMPARE(ghostty_terminal_set(oracle, GHOSTTY_TERMINAL_OPT_WRITE_PTY, reinterpret_cast<const void *>(reply)), GHOSTTY_SUCCESS);
        ghostty_terminal_vt_write(oracle, reinterpret_cast<const uint8_t *>(commands.constData()), commands.size());
        ghostty_terminal_free(oracle);

        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        QByteArray actual;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { actual.append(bytes, length); });
        for (char byte : commands)
            feed(terminal, QByteArray(1, byte));
        QCOMPARE(actual, expected);
    }

    void rejectedQuietFirstChunkDoesNotAffectNextPlacement_data()
    {
        QTest::addColumn<quint32>("quiet");
        QTest::addColumn<QByteArray>("identifier");
        QTest::addColumn<QByteArray>("format");
        QTest::addColumn<QByteArray>("payload");
        for (quint32 quiet : {0U, 1U, 2U, 3U, 4294967295U}) {
            const QByteArray name = "q-" + QByteArray::number(quiet);
            QTest::newRow(QByteArray(name + "-explicit").constData()) << quiet << QByteArray(",i=62") << QByteArray("999") << QByteArray("/wAA");
            QTest::newRow(QByteArray(name + "-numbered").constData()) << quiet << QByteArray(",I=602") << QByteArray("999") << QByteArray("/wAA");
            QTest::newRow(QByteArray(name + "-automatic").constData()) << quiet << QByteArray() << QByteArray("999") << QByteArray("/wAA");
        }
        QTest::newRow("empty-id-less-payload") << quint32(2) << QByteArray() << QByteArray("999") << QByteArray();
        QTest::newRow("invalid-id-less-base64") << quint32(2) << QByteArray() << QByteArray("32") << QByteArray("!!!!");
    }

    void rejectedQuietFirstChunkDoesNotAffectNextPlacement()
    {
        QFETCH(quint32, quiet);
        QFETCH(QByteArray, identifier);
        QFETCH(QByteArray, format);
        QFETCH(QByteArray, payload);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        QByteArray replies;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { replies.append(bytes, length); });
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1,q=2;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=64,p=1,C=1,q=2;/wAA/w==\033\\");
        // Both a load-initiation failure and a parser-rejected payload must
        // leave the next transfer free to supply its own placement fields.
        feed(terminal, "\033_Ga=T,f=" + format + ",s=1,v=1,p=2,P=61,Q=1,V=1,C=1,m=1,q="
                       + QByteArray::number(quiet) + identifier + ';' + payload + "\033\\");
        QCOMPARE(terminal.inlineImages().size(), 2);
        if (quiet < 2 && !identifier.isEmpty())
            QVERIFY(replies.contains(";EINVAL:"));
        else
            QVERIFY(replies.isEmpty());
        replies.clear();
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=63,p=3,P=64,Q=1,V=1,C=1;AAD//w==\033\\");
        QCOMPARE(replies, QByteArray("\033_Gi=63,p=3;OK\033\\"));
        QCOMPARE(terminal.inlineImages().size(), 3);
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 63; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->placement, quint32(3));
        QCOMPARE(child->parent.image, quint32(64));
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 3);
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QCOMPARE(terminal.inlineImages().size(), 2);
        feed(terminal, "\033_Ga=d,d=i,i=64,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void rejectedChunkHeaderKeepsPendingTransfer_data()
    {
        QTest::addColumn<QByteArray>("header");
        QTest::newRow("compression") << QByteArray("m=0,o=x");
        QTest::newRow("medium") << QByteArray("m=0,t=x");
        QTest::newRow("numeric-field") << QByteArray("m=0,s=bad");
    }

    void rejectedChunkHeaderKeepsPendingTransfer()
    {
        QFETCH(QByteArray, header);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        QByteArray replies;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { replies.append(bytes, length); });
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,C=1,q=2;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=2,v=1,I=602,p=2,P=61,Q=1,V=1,C=1,m=1,q=2;/wAA\033\\");
        // Its payload is valid, but this header is rejected before dispatch.
        feed(terminal, "\033_G" + header + ";/wAA//8=\033\\");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QVERIFY(replies.isEmpty());
        feed(terminal, "\033_Gm=0;/wAA//8=\033\\");
        QCOMPARE(terminal.inlineImages().size(), 2);
        QVERIFY(replies.isEmpty());
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.number == 602; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->parent.image, quint32(61));
        QCOMPARE(child->placement, quint32(2));
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 2);
        feed(terminal, "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void numberedSilentValuesSurviveHistoryDeletion_data()
    {
        QTest::addColumn<QByteArray>("quiet");
        QTest::newRow("two") << QByteArray("2");
        QTest::newRow("three") << QByteArray("3");
        QTest::newRow("larger") << QByteArray("255");
        QTest::newRow("maximum") << QByteArray("4294967295");
    }

    void numberedSilentValuesSurviveHistoryDeletion()
    {
        QFETCH(QByteArray, quiet);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        QByteArray replies;
        connect(&terminal, &Emulation::sendData, this, [&](const char *bytes, int length) { replies.append(bytes, length); });
        feed(terminal, "\033_Ga=t,f=32,s=1,v=1,I=602,q=" + quiet + ";/wAA/w==\033\\");
        feed(terminal, "\033_Ga=p,I=602,p=1,C=1,q=" + quiet + ";\033\\");
        feed(terminal, "\033_Ga=p,I=999,p=1,q=" + quiet + ";\033\\");
        QVERIFY(replies.isEmpty());
        QCOMPARE(terminal.inlineImages().size(), 1);
        QCOMPARE(terminal.inlineImages().front().number, quint32(602));
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QVERIFY(terminal.inlineImages().front().line < terminal.imageHistoryLines());
        feed(terminal, "\033_Ga=d,d=n,I=602,p=1;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
        QVERIFY(replies.isEmpty());
    }

    void offscreenCollidingPlacementIdsRetainTheirParents_data()
    {
        QTest::addColumn<bool>("retireExplicit");
        QTest::newRow("both-survive") << false;
        QTest::newRow("explicit-parent-deleted-offscreen") << true;
    }

    void offscreenCollidingPlacementIdsRetainTheirParents()
    {
        QFETCH(bool, retireExplicit);
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=60,p=1,C=1;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=90,C=1;/wAA/w==\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=61,p=1,P=60,Q=1,V=8,C=1,z=3;/wAA/w==\033\\"
                       "\033_Ga=p,i=61,P=60,Q=1,V=8,C=1,z=4;\033\\"
                       "\033_Ga=T,f=32,s=1,v=1,i=62,p=1,P=61,V=-7,C=1;AAD//w==\033\\");
        // Parent 61 has explicit p=1 and anonymous internal ID 1, both
        // outside the viewport. Omitted Q must prefer the explicit parent.
        const auto child = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 62; });
        QVERIFY(child != terminal.inlineImages().cend());
        QCOMPARE(child->parent.image, quint32(61));
        QCOMPARE(child->parent.placement, quint32(1));
        QVERIFY(!child->parent.anonymous);
        quint32 childId = 62;
        if (retireExplicit) {
            feed(terminal, "\033_Ga=d,d=z,z=3;\033\\");
            QVERIFY(std::none_of(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 62; }));
            feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=63,p=1,P=61,V=-7,C=1;AAD//w==\033\\");
            childId = 63;
            const auto survivor = std::find_if(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [](const auto &image) { return image.id == 63; });
            QVERIFY(survivor != terminal.inlineImages().cend());
            QCOMPARE(survivor->parent.image, quint32(61));
            QVERIFY(survivor->parent.anonymous);
        }
        feed(terminal, "\r\none\r\ntwo\r\nthree");
        QVERIFY(std::any_of(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [&](const auto &image) { return image.id == childId; }));
        feed(terminal, retireExplicit ? "\033_Ga=d,d=i,i=61;\033\\" : "\033_Ga=d,d=i,i=61,p=1;\033\\");
        QVERIFY(std::none_of(terminal.inlineImages().cbegin(), terminal.inlineImages().cend(), [&](const auto &image) { return image.id == childId; }));
    }

    void retransmissionRemovesOldGeometry()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "\033_Ga=T,f=32,s=1,v=1,i=71,p=1,C=1;/wAA/w==\033\\\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 1);
        const QImage saved = terminal.inlineImages().front().pixels;
        QByteArray replacement(4 * 2 * 2, '\0');
        for (int pixel = 0; pixel < 4; ++pixel) {
            replacement[pixel * 4 + 2] = char(255);
            replacement[pixel * 4 + 3] = char(255);
        }
        feed(terminal, "\033_Ga=t,f=32,s=2,v=2,i=71;" + replacement.toBase64() + "\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
        QCOMPARE(saved.pixelColor(0, 0), QColor(Qt::red));
        feed(terminal, "\033_Ga=p,i=71,p=1,C=1;\033\\");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QCOMPARE(terminal.inlineImages().front().size, QSize(2, 2));
        QCOMPARE(terminal.inlineImages().front().source, QRect(0, 0, 2, 2));
        QCOMPARE(terminal.inlineImages().front().pixels.pixelColor(1, 1), QColor(Qt::blue));
    }

    void archivedDeletionMatchesGhosttyPayloadValidation_data()
    {
        QTest::addColumn<QByteArray>("payload");
        QTest::newRow("invalid-alphabet") << QByteArray("!!!!");
        QTest::newRow("misplaced-padding") << QByteArray("AA=A");
        QTest::newRow("valid-data") << QByteArray("AAAA");
        QTest::newRow("whitespace") << QByteArray("AA AA");
    }

    void archivedDeletionMatchesGhosttyPayloadValidation()
    {
        QFETCH(QByteArray, payload);
        const QByteArray imageCommand("\033_Ga=T,f=32,s=1,v=1,i=81,p=1,C=1;/wAA/w==\033\\");
        const QByteArray deletion = "\033_Ga=d,d=I,i=81;" + payload + "\033\\";
        GhosttyTerminal oracle = nullptr;
        QCOMPARE(ghostty_terminal_new(nullptr, &oracle, 8, 3), GHOSTTY_SUCCESS);
        QCOMPARE(ghostty_terminal_resize(oracle, 8, 3, 8, 16), GHOSTTY_SUCCESS);
        ghostty_terminal_vt_write(oracle, reinterpret_cast<const uint8_t *>(imageCommand.constData()), imageCommand.size());
        ghostty_terminal_vt_write(oracle, reinterpret_cast<const uint8_t *>(deletion.constData()), deletion.size());
        GhosttyKittyGraphics storage = nullptr;
        QCOMPARE(ghostty_terminal_get(oracle, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &storage), GHOSTTY_SUCCESS);
        const bool kept = ghostty_kitty_graphics_image(storage, 81) != nullptr;
        ghostty_terminal_free(oracle);

        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, imageCommand + "\r\none\r\ntwo\r\nthree");
        QCOMPARE(terminal.inlineImages().size(), 1);
        for (char byte : deletion)
            feed(terminal, QByteArray(1, byte));
        QCOMPARE(terminal.inlineImages().size(), kept ? 1 : 0);
    }

    void screenClearArchivesImagesWithText()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(3, 8);
        terminal.setCellSize(QSize(8, 16));
        terminal.setHistory(HistoryTypeFile());
        feed(terminal, "saved\r\033_Ga=T,f=32,s=1,v=1,i=29,p=1,c=1,r=1,C=1;/wAA/w==\033\\");
        const qint64 line = terminal.inlineImages().front().line;
        terminal.clearEntireScreen();
        QVERIFY(text(terminal).contains("saved"));
        QCOMPARE(terminal.imageHistoryLines(), qint64(2));
        QCOMPARE(terminal.inlineImages().size(), 1);
        QCOMPARE(terminal.inlineImages().front().line, line);
        QVERIFY(terminal.inlineImages().front().line < terminal.imageHistoryLines());
        feed(terminal, "\033_Ga=d,d=i,i=29;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void kittyPixelsPlacementsAndScreens()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(8, 20);
        terminal.setCellSize(QSize(8, 16));
        const QByteArray command = "\033_Ga=T,f=32,s=1,v=1,i=17,p=3,c=2,r=2,z=-1;/wAA/w==\033\\";
        feed(terminal, command);
        QCOMPARE(terminal.inlineImages().size(), 1);
        auto picture = terminal.inlineImages().front();
        QCOMPARE(picture.id, quint32(17));
        QCOMPARE(picture.placement, quint32(3));
        QCOMPARE(picture.layer, TerminalImage::BelowText);
        QCOMPARE(picture.pixels.pixelColor(0, 0), QColor(Qt::red));
        QCOMPARE(picture.size, QSize(16, 32));
        feed(terminal, "\033[?1049h");
        QVERIFY(terminal.inlineImages().isEmpty());
        feed(terminal, "\033[?1049l");
        QCOMPARE(terminal.inlineImages().size(), 1);
        feed(terminal, "\033_Ga=d,d=I,i=17;\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
        // An exported frame must remain valid after image deletion.
        QCOMPARE(picture.pixels.pixelColor(0, 0), QColor(Qt::red));
        feed(terminal, command);
        terminal.reset();
        QVERIFY(terminal.inlineImages().isEmpty());
    }

    void kittyPngAndSynchronizedOutput()
    {
        GhosttyEmulation terminal;
        terminal.setImageSize(8, 20);
        terminal.setCellSize(QSize(8, 16));
        QImage source(2, 2, QImage::Format_RGBA8888);
        source.fill(Qt::green);
        QByteArray bytes;
        QBuffer buffer(&bytes);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(source.save(&buffer, "PNG"));
        feed(terminal, "\033[?2026h");
        feed(terminal, "\033_Ga=T,f=100,i=9;" + bytes.toBase64() + "\033\\");
        QVERIFY(terminal.inlineImages().isEmpty());
        feed(terminal, "\033[?2026l");
        QCOMPARE(terminal.inlineImages().size(), 1);
        QCOMPARE(terminal.inlineImages().front().pixels.pixelColor(1, 1), QColor(Qt::green));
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
