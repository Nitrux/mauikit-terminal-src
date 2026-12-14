// SPDX-License-Identifier: GPL-2.0-or-later
#include "GhosttyEmulation.h"
#include "TerminalDisplay.h"
#include "Session.h"
#include "ScreenWindow.h"

#include <QDesktopServices>
#include <QFontDatabase>
#include <QSignalSpy>
#include <QUrl>
#include <QQuickWindow>
#include <QTest>
#include <QSGGeometryNode>
#include <QSGTextureMaterial>
#include <QSet>
#include <atomic>

using namespace Konsole;

class UrlHandler : public QObject
{
    Q_OBJECT
public:
    UrlHandler() { QDesktopServices::setUrlHandler(QStringLiteral("https"), this, "open"); }
    ~UrlHandler() override { QDesktopServices::unsetUrlHandler(QStringLiteral("https")); }
    int requests = 0;
    QUrl lastUrl;

public Q_SLOTS:
    void open(const QUrl &url)
    {
        ++requests;
        lastUrl = url;
    }
};

class RenderProbe : public TerminalDisplay
{
public:
    using TerminalDisplay::TerminalDisplay;
    std::atomic<int> imageNodes{0};
    std::atomic<int> imageTextures{0};

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *data) override
    {
        auto *root = TerminalDisplay::updatePaintNode(old, data);
        QSet<QSGTexture *> textures;
        int nodes = 0;
        const auto inspect = [&](auto &&self, QSGNode *node) -> void {
            if (!node)
                return;
            if (node->type() == QSGNode::GeometryNodeType) {
                auto *geometry = static_cast<QSGGeometryNode *>(node);
                if (auto *material = dynamic_cast<QSGTextureMaterial *>(geometry->material())) {
                    ++nodes;
                    textures.insert(material->texture());
                }
            }
            for (auto *child = node->firstChild(); child; child = child->nextSibling())
                self(self, child);
        };
        inspect(inspect, root);
        imageNodes.store(nodes);
        imageTextures.store(textures.size());
        return root;
    }
};

class TerminalDisplayTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void controlClickOpensUrl_data()
    {
        QTest::addColumn<int>("columns");
        QTest::addColumn<int>("line");
        QTest::newRow("single-line") << 80 << 0;
        QTest::newRow("wrapped") << 20 << 1;
    }

    void controlClickOpensUrl()
    {
        QFETCH(int, columns);
        QFETCH(int, line);
        UrlHandler handler;
        GhosttyEmulation terminal;
        QQuickWindow window;
        TerminalDisplay display(window.contentItem());
        display.setVTFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        const QSize cell = display.property("fontMetrics").toSize();
        display.setWidth(cell.width() * columns);
        display.setHeight(cell.height() * 8);
        terminal.setImageSize(display.lines(), display.columns());
        display.setScreenWindow(terminal.createWindow());
        const QByteArray url("https://nxos.org/documentation/software-management/appfinder/");
        const auto feed = [&](const QByteArray &bytes) {
            terminal.receiveData(bytes.constData(), bytes.size());
            display.screenWindow()->notifyOutputChanged();
        };
        feed(url);
        const int x = cell.width() * 5;
        const int y = cell.height() * line + cell.height() / 2;
        const auto click = [&](Qt::KeyboardModifiers modifiers) {
            display.simulateMousePress(x, y, Qt::LeftButton, Qt::LeftButton, modifiers);
            display.simulateMouseRelease(x, y, Qt::LeftButton, Qt::NoButton, modifiers);
        };
        // Ordinary selection must not launch the browser.
        click(Qt::NoModifier);
        QCOMPARE(handler.requests, 0);
        click(Qt::ControlModifier);
        QCOMPARE(handler.requests, 1);
        QCOMPARE(handler.lastUrl, QUrl(QString::fromLatin1(url)));

        // Applications with mouse reporting keep Ctrl-click; Shift explicitly
        // overrides their mouse handling for local link activation.
        display.setUsesMouse(false);
        QSignalSpy mouse(&display, &TerminalDisplay::mouseSignal);
        click(Qt::ControlModifier);
        QCOMPARE(handler.requests, 1);
        QCOMPARE(mouse.count(), 2);
        mouse.clear();
        click(Qt::ControlModifier | Qt::ShiftModifier);
        QCOMPARE(handler.requests, 2);
        QCOMPARE(mouse.count(), 0);

        // A cached hotspot must not open a link after its text disappears.
        display.setUsesMouse(true);
        feed("\033[2J\033[H");
        click(Qt::ControlModifier);
        QCOMPARE(handler.requests, 2);

        // Whitespace after one URL must not pick a URL from a later line.
        feed("https://nxos.org/\r\nhttps://nxos.org/docs");
        display.updateFilters();
        QVERIFY(display.filterChain()->hotSpotAt(0, 5));
        QVERIFY(!display.filterChain()->hotSpotAt(0, display.columns() - 1));
    }

    void sessionMouseModeKeepsShellClicksLocal()
    {
        Session session;
        QQuickWindow window;
        TerminalDisplay display(window.contentItem());
        display.setVTFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        const QSize cell = display.property("fontMetrics").toSize();
        display.setWidth(cell.width() * 20);
        display.setHeight(cell.height() * 8);
        session.setView(&display);
        auto *terminal = session.emulation();
        const auto feed = [&](const QByteArray &bytes) { terminal->receiveData(bytes.constData(), bytes.size()); };
        // usesMouse() is the legacy local-selection flag; the QML property
        // terminalUsesMouse exposes whether the application receives events.
        QVERIFY(!terminal->programUsesMouse());
        QVERIFY(display.usesMouse());
        QVERIFY(!display.property("terminalUsesMouse").toBool());
        feed("\033[?1000h\033[?1006h");
        QVERIFY(terminal->programUsesMouse());
        QVERIFY(!display.usesMouse());
        QVERIFY(display.property("terminalUsesMouse").toBool());
        feed("\033[?1000l");
        QVERIFY(!terminal->programUsesMouse());
        QVERIFY(display.usesMouse());
        QVERIFY(!display.property("terminalUsesMouse").toBool());
    }

    void emojiAreDrawnInColor_data()
    {
        QTest::addColumn<QString>("contents");
        QTest::newRow("face") << QString::fromUtf8("😀");
        QTest::newRow("variation-selector") << QString::fromUtf8("❤️");
        QTest::newRow("joined") << QString::fromUtf8("👩‍💻");
        QTest::newRow("flag") << QString::fromUtf8("🇲🇽");
        QTest::newRow("keycap") << QString::fromUtf8("1️⃣");
    }

    void emojiAreDrawnInColor()
    {
        QFETCH(QString, contents);
        const auto families = QFontDatabase::families();
        if (!families.contains(QStringLiteral("Noto Color Emoji"))
            || !families.contains(QStringLiteral("Liberation Mono")))
            QSKIP("This test requires Noto Color Emoji and Liberation Mono");
        GhosttyEmulation terminal;
        QQuickWindow window;
        TerminalDisplay display(window.contentItem());
        display.setVTFont(QFont(QStringLiteral("Liberation Mono")));
        const QSize cell = display.property("fontMetrics").toSize();
        display.setWidth(cell.width() * 8);
        display.setHeight(cell.height() * 4);
        window.resize(qRound(display.width()), qRound(display.height()));
        terminal.setImageSize(display.lines(), display.columns());
        display.setScreenWindow(terminal.createWindow());
        window.show();
        if (!QTest::qWaitForWindowExposed(&window))
            QSKIP("This test requires an exposed Qt Quick window");
        const auto hasColor = [&] {
            const QImage frame = window.grabWindow();
            for (int y = 0; y < frame.height(); ++y) {
                for (int x = 0; x < frame.width(); ++x) {
                    const QColor color = frame.pixelColor(x, y);
                    if (color.alpha() && color.hsvSaturation() > 128)
                        return true;
                }
            }
            return false;
        };
        const QByteArray commands = QByteArray("\033[?25l\033[37;40m") + contents.toUtf8();
        terminal.receiveData(commands.constData(), commands.size());
        QTRY_VERIFY(hasColor());
        const QByteArray erase("\033[2J\033[HASCII 123");
        terminal.receiveData(erase.constData(), erase.size());
        display.screenWindow()->notifyOutputChanged();
        window.grabWindow();
        QTRY_VERIFY(!hasColor());
    }

    void distinctCropsShareTexture()
    {
        GhosttyEmulation terminal;
        QQuickWindow window;
        RenderProbe display(window.contentItem());
        display.setVTFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        const QSize cell = display.property("fontMetrics").toSize();
        display.setWidth(cell.width() * 20);
        display.setHeight(cell.height() * 8);
        window.resize(qRound(display.width()), qRound(display.height()));
        terminal.setImageSize(display.lines(), display.columns());
        display.setScreenWindow(terminal.createWindow());
        connect(&terminal, &GhosttyEmulation::imagesChanged, &display, &TerminalDisplay::setInlineImages);
        window.show();
        if (!QTest::qWaitForWindowExposed(&window))
            QSKIP("This test requires an exposed Qt Quick window");
        terminal.setCellSize((QSizeF(cell) * window.effectiveDevicePixelRatio()).toSize());
        QByteArray pixels(64 * 4, char(255));
        QByteArray commands = "\033[?25l\033_Ga=t,f=32,s=64,v=1,i=37;" + pixels.toBase64() + "\033\\";
        for (int crop = 0; crop < 32; ++crop)
            commands += "\033_Ga=p,i=37,p=" + QByteArray::number(crop + 1) + ",c=4,r=4,C=1,x="
                + QByteArray::number(crop) + ",w=" + QByteArray::number(64 - crop) + ";\033\\";
        terminal.receiveData(commands.constData(), commands.size());
        QCOMPARE(terminal.inlineImages().size(), 32);
        QTRY_COMPARE(display.imageNodes.load(), 32);
        QTRY_COMPARE(display.imageTextures.load(), 1);
    }

    void inlineImagesAreDrawnAndRemoved_data()
    {
        QTest::addColumn<bool>("rotated");
        QTest::addColumn<bool>("cropped");
        QTest::addColumn<bool>("background");
        QTest::newRow("image") << false << false << false;
        QTest::newRow("rotated-clip") << true << false << false;
        QTest::newRow("crop-edge") << false << true << false;
        QTest::newRow("explicit-background") << false << false << true;
    }

    void inlineImagesAreDrawnAndRemoved()
    {
        QFETCH(bool, rotated);
        QFETCH(bool, cropped);
        QFETCH(bool, background);
        GhosttyEmulation terminal;
        QQuickWindow window;
        TerminalDisplay display(window.contentItem());
        display.setVTFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        const QSize cell = display.property("fontMetrics").toSize();
        display.setWidth(cell.width() * 20);
        display.setHeight(cell.height() * 8);
        window.resize(qRound(display.width()), qRound(display.height()));
        terminal.setImageSize(display.lines(), display.columns());
        display.setScreenWindow(terminal.createWindow());
        connect(&terminal, &GhosttyEmulation::imagesChanged, &display, &TerminalDisplay::setInlineImages);
        if (rotated)
            display.setRotation(15);
        window.show();
        if (!QTest::qWaitForWindowExposed(&window))
            QSKIP("This test requires an exposed Qt Quick window");
        const qreal ratio = window.effectiveDevicePixelRatio();
        terminal.setCellSize((QSizeF(cell) * ratio).toSize());
        auto feed = [&](const QByteArray &bytes) { terminal.receiveData(bytes.constData(), bytes.size()); };
        const QPointF scenePoint = display.mapToScene(QPointF(cell.width() * (cropped ? 3 : 2), cell.height() * 2));
        const QPoint center(qRound(scenePoint.x() * ratio), qRound(scenePoint.y() * ratio));
        auto sample = [&] {
            const QImage frame = window.grabWindow();
            return frame.rect().contains(center) ? frame.pixelColor(center) : QColor();
        };
        // Exercise the full engine -> snapshot -> texture -> scene graph path.
        feed("\033[?25l");
        if (cropped)
            feed("\033_Ga=T,f=32,s=2,v=1,i=37,c=4,r=4,x=0,y=0,w=1,h=1;/wAA/wAA//8=\033\\");
        else if (background)
            feed("\033_Ga=T,f=32,s=1,v=1,i=37,c=4,r=4,z=-1073741825;/wAA/w==\033\\");
        else
            feed("\033_Ga=T,f=32,s=1,v=1,i=37,c=4,r=4;/wAA/w==\033\\");
        QTRY_COMPARE(sample(), QColor(Qt::red));
        if (background) {
            const QColor color = display.property("backgroundColor").value<QColor>();
            feed("\033[48;2;" + QByteArray::number(color.red()) + ';' + QByteArray::number(color.green()) + ';'
                 + QByteArray::number(color.blue()) + 'm');
            for (int row = 1; row <= 4; ++row)
                feed("\033[" + QByteArray::number(row) + ";1H    ");
            QTRY_COMPARE(sample(), color);
        }
        feed("\033_Ga=d,d=I,i=37;\033\\");
        QTRY_VERIFY(sample().isValid() && sample() != QColor(Qt::red));
    }
};

QTEST_MAIN(TerminalDisplayTest)
#include "terminaldisplaytest.moc"
