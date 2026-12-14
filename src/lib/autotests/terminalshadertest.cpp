// SPDX-License-Identifier: GPL-2.0-or-later
#include "GhosttyEmulation.h"
#include "ScreenWindow.h"
#include "TerminalDisplay.h"
#include "TerminalShader.h"

#include <QFile>
#include <QFontDatabase>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QTest>
#include <QtMath>
#include <memory>

using namespace Konsole;

class TerminalShaderTest : public QObject
{
    Q_OBJECT

    static QByteArray passThrough()
    {
        return "void mainImage(out vec4 color, in vec2 p) { color = texture(iChannel0, p / iResolution.xy); }";
    }

    static QUrl writeShader(QTemporaryDir &directory, const QByteArray &body)
    {
        const QString path = directory.filePath(QStringLiteral("test.glsl"));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(body) != body.size())
            return {};
        return QUrl::fromLocalFile(path);
    }

    static void sizeTerminal(TerminalDisplay *display, QQuickWindow &window, GhosttyEmulation &terminal)
    {
        display->setParentItem(window.contentItem());
        display->setVTFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        const QSize cell = display->property("fontMetrics").toSize();
        display->setWidth(cell.width() * 16);
        display->setHeight(cell.height() * 8);
        window.resize(qCeil(display->width()), qCeil(display->height()));
        terminal.setImageSize(display->lines(), display->columns());
        display->setScreenWindow(terminal.createWindow());
        display->screenWindow()->notifyOutputChanged();
    }

    static std::unique_ptr<TerminalDisplay> createTerminal(QQmlEngine &engine)
    {
        QQmlComponent component(&engine);
        component.setData(R"(
import QtQuick
import TerminalShaderTest 1.0
TerminalDisplay {
    id: terminal
    layer.enabled: shader.active
    layer.samplerName: "source"
    layer.effect: TerminalShaderEffect { controller: terminal.shader }
}
)", QUrl());
        auto *display = qobject_cast<TerminalDisplay *>(component.create());
        if (!display)
            qWarning() << component.errors();
        return std::unique_ptr<TerminalDisplay>(display);
    }

private Q_SLOTS:
    void initTestCase()
    {
        qunsetenv("MAUIKIT_TERMINAL_CUSTOM_SHADER");
        qmlRegisterAnonymousType<TerminalShader>("TerminalShaderTest", 1);
        qmlRegisterType<TerminalDisplay>("TerminalShaderTest", 1, 0, "TerminalDisplay");
        qmlRegisterType<TerminalShaderEffect>("TerminalShaderTest", 1, 0, "TerminalShaderEffect");
    }

    void environmentShaderBeforeScreenAllocation()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QUrl url = writeShader(directory, passThrough());
        QVERIFY(!url.isEmpty());
        GhosttyEmulation terminal;
        QQuickWindow window;
        qputenv("MAUIKIT_TERMINAL_CUSTOM_SHADER", url.toLocalFile().toUtf8());
        // This compiles and captures shader state inside the display constructor,
        // before a screen window has allocated the terminal's character image.
        TerminalDisplay display;
        qunsetenv("MAUIKIT_TERMINAL_CUSTOM_SHADER");
        auto *shader = display.shader();
        QVERIFY2(shader->active(), qPrintable(shader->error()));
        QCOMPARE(shader->uniforms().cursorVisible, 0);

        sizeTerminal(&display, window, terminal);
        window.show();
        if (!QTest::qWaitForWindowExposed(&window))
            QSKIP("This test requires an exposed Qt Quick window");
        // Cursor state becomes available normally once the first image exists.
        QTRY_COMPARE(shader->uniforms().cursorVisible, 1);
    }

    void shaderCompilationAndErrors()
    {
        TerminalDisplay display;
        auto *shader = display.shader();
        QVERIFY(!shader->active());
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QUrl url = writeShader(directory, passThrough());
        QVERIFY(!url.isEmpty());
        shader->setSource(url);
        QVERIFY2(shader->active(), qPrintable(shader->error()));
        QVERIFY(shader->error().isEmpty());
        // Reloading the same path must read edited source and preserve a useful
        // error while the unprocessed terminal remains available.
        QVERIFY(!writeShader(directory, "void mainImage( invalid GLSL").isEmpty());
        shader->reload();
        QVERIFY(!shader->active());
        QVERIFY(!shader->error().isEmpty());
        QVERIFY(!writeShader(directory, passThrough()).isEmpty());
        shader->reload();
        QVERIFY2(shader->active(), qPrintable(shader->error()));
        shader->setSource({});
        QVERIFY(!shader->active());
        QVERIFY(shader->error().isEmpty());
        shader->setSource(QUrl::fromLocalFile(directory.filePath(QStringLiteral("missing.glsl"))));
        QVERIFY(!shader->active());
        QVERIFY(!shader->error().isEmpty());
    }

    void passThroughKeepsImageOrientationAndColors()
    {
        QQmlEngine engine;
        GhosttyEmulation terminal;
        QQuickWindow window;
        auto display = createTerminal(engine);
        QVERIFY(display);
        sizeTerminal(display.get(), window, terminal);
        const QColor background(53, 73, 109);
        display->setTerminalColors(Qt::white, background, {});
        connect(&terminal, &GhosttyEmulation::imagesChanged, display.get(), &TerminalDisplay::setInlineImages);
        window.show();
        if (!QTest::qWaitForWindowExposed(&window))
            QSKIP("This test requires an exposed Qt Quick window");
        const QSize cell = display->property("fontMetrics").toSize();
        const qreal ratio = window.effectiveDevicePixelRatio();
        terminal.setCellSize((QSizeF(cell) * ratio).toSize());
        QByteArray pixels;
        for (const auto &color : {QColor(Qt::red), QColor(Qt::green), QColor(Qt::blue), QColor(Qt::yellow)}) {
            pixels.append(char(color.red()));
            pixels.append(char(color.green()));
            pixels.append(char(color.blue()));
            pixels.append(char(255));
        }
        const QByteArray input = QByteArray("\033[?25l\033_Ga=T,f=32,s=2,v=2,i=37,c=4,r=4;") + pixels.toBase64() + "\033\\";
        terminal.receiveData(input.constData(), input.size());
        display->screenWindow()->notifyOutputChanged();
        const auto sample = [&](qreal x, qreal y) {
            const QImage image = window.grabWindow();
            const QPoint point(qRound(cell.width() * x * ratio), qRound(cell.height() * y * ratio));
            return image.rect().contains(point) ? image.pixelColor(point) : QColor();
        };
        QTRY_COMPARE(sample(0.5, 0.5), QColor(Qt::red));
        QTemporaryDir directory;
        display->shader()->setSource(writeShader(directory, passThrough()));
        QVERIFY2(display->shader()->active(), qPrintable(display->shader()->error()));
        // Four corners catch vertical flips; a non-primary background catches
        // missing or double sRGB conversion. Allow one unit of GPU rounding.
        const auto close = [](QColor a, QColor b) {
            return a.isValid() && qAbs(a.red() - b.red()) <= 1 && qAbs(a.green() - b.green()) <= 1
                && qAbs(a.blue() - b.blue()) <= 1 && a.alpha() == b.alpha();
        };
        QTRY_VERIFY(close(sample(0.5, 0.5), Qt::red));
        QTRY_VERIFY(close(sample(3.5, 0.5), Qt::green));
        QTRY_VERIFY(close(sample(0.5, 3.5), Qt::blue));
        QTRY_VERIFY(close(sample(3.5, 3.5), Qt::yellow));
        QTRY_VERIFY(close(sample(6.5, 6.5), background));
    }

    void reloadChangesPixelsAndInvalidShaderRestoresTerminal()
    {
        QQmlEngine engine;
        GhosttyEmulation terminal;
        QQuickWindow window;
        auto display = createTerminal(engine);
        QVERIFY(display);
        sizeTerminal(display.get(), window, terminal);
        display->setTerminalColors(Qt::white, Qt::blue, {});
        window.show();
        if (!QTest::qWaitForWindowExposed(&window))
            QSKIP("This test requires an exposed Qt Quick window");
        const auto sample = [&] {
            const QImage image = window.grabWindow();
            return image.isNull() ? QColor() : image.pixelColor(image.width() / 2, image.height() / 2);
        };
        QTemporaryDir directory;
        auto *shader = display->shader();
        shader->setSource(writeShader(directory, "void mainImage(out vec4 c, in vec2 p) { c = vec4(0, 1, 0, 1); }"));
        QVERIFY2(shader->active(), qPrintable(shader->error()));
        QTRY_COMPARE(sample(), QColor(Qt::green));
        QVERIFY(!writeShader(directory, "void mainImage(out vec4 c, in vec2 p) { c = vec4(1, 0, 0, 1); }").isEmpty());
        shader->reload();
        QVERIFY2(shader->active(), qPrintable(shader->error()));
        QTRY_COMPARE(sample(), QColor(Qt::red));
        QVERIFY(!writeShader(directory, "broken shader").isEmpty());
        shader->reload();
        QVERIFY(!shader->active());
        QTRY_COMPARE(sample(), QColor(Qt::blue));
    }

    void cursorHistoryAndAnimationScheduling()
    {
        QQmlEngine engine;
        GhosttyEmulation terminal;
        QQuickWindow window;
        auto display = createTerminal(engine);
        QVERIFY(display);
        sizeTerminal(display.get(), window, terminal);
        window.show();
        if (!QTest::qWaitForWindowExposed(&window))
            QSKIP("This test requires an exposed Qt Quick window");
        display->forceActiveFocus();
        QTemporaryDir directory;
        auto *shader = display->shader();
        shader->setSource(writeShader(directory, passThrough()));
        QVERIFY2(shader->active(), qPrintable(shader->error()));
        QTRY_VERIFY(shader->uniforms().frame >= 2);
        const auto initial = shader->uniforms().currentCursor;
        const QByteArray move("\033[2;3H");
        terminal.receiveData(move.constData(), move.size());
        display->screenWindow()->notifyOutputChanged();
        QTRY_VERIFY(shader->uniforms().currentCursor.x > initial.x);
        QVERIFY(shader->uniforms().previousCursor == initial);
        const float changed = shader->uniforms().timeCursorChange;
        const auto previous = shader->uniforms().previousCursor;
        const int frame = shader->uniforms().frame;
        QTRY_VERIFY(shader->uniforms().frame > frame + 2);
        QVERIFY(shader->uniforms().previousCursor == previous);
        QCOMPARE(shader->uniforms().timeCursorChange, changed);
        display->setKeyboardCursorShape(Emulation::KeyboardCursorShape::IBeamCursor);
        QTRY_COMPARE(shader->uniforms().currentCursorStyle, 2);
        QVERIFY(shader->uniforms().currentCursor.w > shader->uniforms().currentCursor.z);
        shader->setAnimation(false);
        QTest::qWait(100);
        const int stopped = shader->uniforms().frame;
        QTest::qWait(100);
        QCOMPARE(shader->uniforms().frame, stopped);
        shader->setAnimation(true);
        QTRY_VERIFY(shader->uniforms().frame > stopped);
        window.hide();
        QTest::qWait(100);
        const int hidden = shader->uniforms().frame;
        QTest::qWait(100);
        QCOMPARE(shader->uniforms().frame, hidden);
    }
};

QTEST_MAIN(TerminalShaderTest)
#include "terminalshadertest.moc"
