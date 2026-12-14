// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QQuickItem>
#include <QUrl>
#include <memory>

namespace Konsole
{
class TerminalDisplay;
struct TerminalShaderProgram;

// Each vector occupies one std140 slot, including array elements. The fourth
// component of resolution is iTime; the other unused components are padding.
struct alignas(16) TerminalShaderVector
{
    float x = 0, y = 0, z = 0, w = 0;
    bool operator==(const TerminalShaderVector &) const = default;
};

struct alignas(16) TerminalShaderUniforms
{
    float matrix[16] = {};
    float opacity = 1;
    float padding0[3] = {};
    TerminalShaderVector resolution;
    float timeDelta = 0, frameRate = 0;
    qint32 frame = 0;
    float padding1 = 0;
    TerminalShaderVector channelTime[4];
    TerminalShaderVector channelResolution[4];
    TerminalShaderVector mouse, date;
    float sampleRate = 0;
    float padding2[3] = {};
    TerminalShaderVector currentCursor, previousCursor;
    TerminalShaderVector currentCursorColor, previousCursorColor;
    qint32 currentCursorStyle = 0, previousCursorStyle = 0, cursorVisible = 0;
    float timeCursorChange = 0;
    float timeFocus = 0;
    qint32 focus = 0;
    float padding3[2] = {};
    TerminalShaderVector palette[256];
    TerminalShaderVector backgroundColor, foregroundColor, cursorColor, cursorText;
    TerminalShaderVector selectionForegroundColor, selectionBackgroundColor;
};

class TerminalShader : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QUrl source READ source WRITE setSource NOTIFY sourceChanged)
    Q_PROPERTY(bool animation READ animation WRITE setAnimation NOTIFY animationChanged)
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
public:
    explicit TerminalShader(TerminalDisplay *terminal);
    QUrl source() const { return m_source; }
    void setSource(const QUrl &source);
    bool animation() const { return m_animation; }
    void setAnimation(bool enabled);
    bool active() const { return bool(m_program); }
    QString error() const { return m_error; }
    Q_INVOKABLE void reload();

    // GUI-thread state, copied during scene graph synchronization only.
    const TerminalShaderUniforms &uniforms() const { return m_uniforms; }
    std::shared_ptr<TerminalShaderProgram> program() const { return m_program; }
    void requestFrame();

Q_SIGNALS:
    void sourceChanged();
    void animationChanged();
    void activeChanged();
    void errorChanged();
    void stateChanged();

private:
    void attachWindow(QQuickWindow *window);
    void advanceFrame();
    void captureState();
    void fail(const QString &message);
    TerminalDisplay *m_terminal;
    QUrl m_source;
    QString m_error;
    bool m_animation = true;
    bool m_cursorInitialized = false;
    bool m_framePending = true;
    QElapsedTimer m_clock;
    float m_previousTime = 0;
    quint32 m_nextFrame = 0;
    TerminalShaderUniforms m_uniforms;
    std::shared_ptr<TerminalShaderProgram> m_program;
    QPointer<QQuickWindow> m_window;
    QMetaObject::Connection m_frameConnection;
    QMetaObject::Connection m_focusConnection;
};

// Used as the terminal item's layer.effect. Source is supplied by Qt's layer
// machinery; it is never read back to the CPU or owned by this item.
class TerminalShaderEffect : public QQuickItem
{
    Q_OBJECT
    Q_PROPERTY(QQuickItem *source READ source WRITE setSource NOTIFY sourceChanged)
    Q_PROPERTY(Konsole::TerminalShader *controller READ controller WRITE setController NOTIFY controllerChanged)
public:
    explicit TerminalShaderEffect(QQuickItem *parent = nullptr);
    QQuickItem *source() const { return m_source; }
    void setSource(QQuickItem *source);
    TerminalShader *controller() const { return m_controller; }
    void setController(TerminalShader *controller);
Q_SIGNALS:
    void sourceChanged();
    void controllerChanged();
protected:
    QSGNode *updatePaintNode(QSGNode *, UpdatePaintNodeData *) override;
private:
    QPointer<QQuickItem> m_source;
    QPointer<TerminalShader> m_controller;
    QMetaObject::Connection m_stateConnection;
    QPointer<QObject> m_provider;
    QMetaObject::Connection m_textureConnection;
};
}
