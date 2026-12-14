// SPDX-License-Identifier: GPL-2.0-or-later
#include "TerminalShader.h"
#include "TerminalDisplay.h"
#include "ScreenWindow.h"

#include <QDateTime>
#include <QDebug>
#include <QFile>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QSGDynamicTexture>
#include <QSGGeometryNode>
#include <QSGMaterial>
#include <QSGMaterialShader>
#include <QSGRendererInterface>
#include <QSGTextureProvider>
#include <QtMath>
#include <rhi/qshader.h>
#include <rhi/qshaderbaker.h>
#include <cstddef>
#include <cstring>
#include <functional>

using namespace Konsole;

namespace
{
static_assert(offsetof(TerminalShaderUniforms, resolution) == 80);
static_assert(offsetof(TerminalShaderUniforms, channelTime) == 112);
static_assert(offsetof(TerminalShaderUniforms, currentCursor) == 288);
static_assert(offsetof(TerminalShaderUniforms, palette) == 384);
static_assert(sizeof(TerminalShaderUniforms) == 4576);

// A shared block keeps both shader stages and the CPU layout identical. Input
// names and cursor style values follow Ghostty's custom-shader interface.
const QByteArray uniformBlock = R"(
layout(std140, binding = 0) uniform TerminalUniforms {
    mat4 qt_Matrix;
    float qt_Opacity;
    vec3 iResolution;
    float iTime;
    float iTimeDelta;
    float iFrameRate;
    int iFrame;
    float iChannelTime[4];
    vec3 iChannelResolution[4];
    vec4 iMouse;
    vec4 iDate;
    float iSampleRate;
    vec4 iCurrentCursor;
    vec4 iPreviousCursor;
    vec4 iCurrentCursorColor;
    vec4 iPreviousCursorColor;
    int iCurrentCursorStyle;
    int iPreviousCursorStyle;
    int iCursorVisible;
    float iTimeCursorChange;
    float iTimeFocus;
    int iFocus;
    vec3 iPalette[256];
    vec3 iBackgroundColor;
    vec3 iForegroundColor;
    vec3 iCursorColor;
    vec3 iCursorText;
    vec3 iSelectionForegroundColor;
    vec3 iSelectionBackgroundColor;
    float terminalEndPadding;
};
)";

const QByteArray fragmentInterface = R"(
layout(location = 0) in vec2 terminalUV;
layout(location = 0) out vec4 terminalOutput;
layout(binding = 1) uniform sampler2D iChannel0;
#define CURSORSTYLE_BLOCK 0
#define CURSORSTYLE_BLOCK_HOLLOW 1
#define CURSORSTYLE_BAR 2
#define CURSORSTYLE_UNDERLINE 3
#define CURSORSTYLE_LOCK 4

// Qt layers contain premultiplied sRGB pixels with top-left UVs. Present a
// bottom-left, linear-light image, matching Ghostty's Linux shader defaults.
vec3 terminalDecode(vec3 c) {
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
}
vec3 terminalEncode(vec3 c) {
    c = max(c, vec3(0.0));
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
}
vec4 terminalRead(vec4 c) {
    if (c.a > 0.0) c.rgb = terminalDecode(c.rgb / c.a) * c.a;
    return c;
}
vec4 terminalSample(sampler2D image, vec2 uv) {
    return terminalRead(texture(image, vec2(uv.x, 1.0 - uv.y)));
}
vec4 terminalSample(sampler2D image, vec2 uv, float bias) {
    return terminalRead(texture(image, vec2(uv.x, 1.0 - uv.y), bias));
}
vec4 terminalSampleLod(sampler2D image, vec2 uv, float level) {
    return terminalRead(textureLod(image, vec2(uv.x, 1.0 - uv.y), level));
}
vec4 terminalFetch(sampler2D image, ivec2 p, int level) {
    return terminalRead(texelFetch(image, ivec2(p.x, textureSize(image, level).y - 1 - p.y), level));
}
#define texture terminalSample
#define texture2D terminalSample
#define textureLod terminalSampleLod
#define texelFetch terminalFetch
#define gl_FragCoord vec4(terminalUV.x * iResolution.x, (1.0 - terminalUV.y) * iResolution.y, 0.0, 1.0)
)";

QShader bake(const QByteArray &source, QShader::Stage stage, QString &error)
{
    QShaderBaker baker;
    baker.setBreakOnShaderTranslationError(true);
    baker.setSourceString(source, stage);
    baker.setGeneratedShaders({{QShader::SpirvShader, QShaderVersion(100)},
                               {QShader::GlslShader, QShaderVersion(330)},
                               {QShader::GlslShader, QShaderVersion(300, QShaderVersion::GlslEs)},
                               {QShader::HlslShader, QShaderVersion(50)},
                               {QShader::MslShader, QShaderVersion(12)}});
    if (stage == QShader::VertexStage)
        baker.setGeneratedShaderVariants({QShader::StandardShader, QShader::BatchableVertexShader});
    else
        baker.setGeneratedShaderVariants({QShader::StandardShader});
    auto shader = baker.bake();
    if (!shader.isValid())
        error = baker.errorMessage();
    return shader;
}

TerminalShaderVector vector(const QColor &color)
{
    return {float(color.redF()), float(color.greenF()), float(color.blueF()), float(color.alphaF())};
}
}

struct Konsole::TerminalShaderProgram
{
    QShader vertex, fragment;
    QSGMaterialType type;
};

TerminalShader::TerminalShader(TerminalDisplay *terminal)
    : QObject(terminal), m_terminal(terminal)
{
    m_clock.start();
    connect(terminal, &QQuickItem::windowChanged, this, &TerminalShader::attachWindow);
    connect(terminal, &QQuickItem::visibleChanged, this, &TerminalShader::requestFrame);
    connect(terminal, &QQuickItem::activeFocusChanged, this, &TerminalShader::requestFrame);
    connect(terminal, &TerminalDisplay::colorTableChanged, this, &TerminalShader::requestFrame);
    attachWindow(terminal->window());
    const QString path = qEnvironmentVariable("MAUIKIT_TERMINAL_CUSTOM_SHADER");
    if (!path.isEmpty())
        setSource(QUrl::fromLocalFile(path));
}

void TerminalShader::attachWindow(QQuickWindow *window)
{
    disconnect(m_frameConnection);
    disconnect(m_focusConnection);
    m_window = window;
    if (window) {
        m_frameConnection = connect(window, &QQuickWindow::afterAnimating, this, &TerminalShader::advanceFrame);
        m_focusConnection = connect(window, &QWindow::activeChanged, this, &TerminalShader::requestFrame);
    }
    requestFrame();
}

void TerminalShader::requestFrame()
{
    m_framePending = true;
    if (active() && m_window && m_window->rendererInterface()->graphicsApi() == QSGRendererInterface::Software) {
        fail(tr("Custom terminal shaders require a GPU scene graph backend."));
        return;
    }
    if (active() && m_window && m_terminal->isVisible())
        m_window->update();
}

void TerminalShader::setSource(const QUrl &source)
{
    if (m_source == source)
        return;
    m_source = source;
    Q_EMIT sourceChanged();
    reload();
}

void TerminalShader::setAnimation(bool enabled)
{
    if (m_animation == enabled)
        return;
    m_animation = enabled;
    Q_EMIT animationChanged();
    requestFrame();
}

void TerminalShader::fail(const QString &message)
{
    const bool wasActive = active();
    m_program.reset();
    m_error = message;
    if (!message.isEmpty())
        qWarning().noquote() << "Terminal custom shader:" << message;
    Q_EMIT errorChanged();
    if (wasActive)
        Q_EMIT activeChanged();
    Q_EMIT stateChanged();
}

void TerminalShader::reload()
{
    if (m_source.isEmpty()) {
        fail({});
        return;
    }
    QUrl url = m_source;
    if (url.isRelative()) {
        if (auto *context = QQmlEngine::contextForObject(m_terminal))
            url = context->resolvedUrl(url);
        else
            url = QUrl::fromLocalFile(url.toString());
    }
    QString path;
    if (url.isLocalFile())
        path = url.toLocalFile();
    else if (url.scheme() == QLatin1String("qrc"))
        path = QLatin1Char(':') + url.path();
    else {
        fail(tr("Custom shaders must use a local file or a Qt resource URL."));
        return;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        fail(file.errorString());
        return;
    }
    const QByteArray body = file.readAll();
    QString error;
    auto program = std::make_shared<TerminalShaderProgram>();
    program->vertex = bake(QByteArray("#version 440\n") + uniformBlock + R"(
layout(location = 0) in vec4 position;
layout(location = 1) in vec2 coordinate;
layout(location = 0) out vec2 terminalUV;
void main() { terminalUV = coordinate; gl_Position = qt_Matrix * position; }
)", QShader::VertexStage, error);
    if (!program->vertex.isValid()) {
        fail(error);
        return;
    }
    program->fragment = bake(QByteArray("#version 440\n") + uniformBlock + fragmentInterface + "\n#line 1\n" + body + R"(
#undef gl_FragCoord
void main() {
    vec4 color;
    mainImage(color, vec2(terminalUV.x, 1.0 - terminalUV.y) * iResolution.xy);
    if (color.a > 0.0) color.rgb = terminalEncode(color.rgb / color.a) * color.a;
    terminalOutput = color * qt_Opacity;
}
)", QShader::FragmentStage, error);
    if (!program->fragment.isValid()) {
        fail(error);
        return;
    }
    const bool wasActive = active();
    m_program = std::move(program);
    m_error.clear();
    m_clock.restart();
    m_previousTime = 0;
    m_nextFrame = 0;
    m_cursorInitialized = false;
    m_uniforms = {};
    captureState();
    Q_EMIT errorChanged();
    if (!wasActive)
        Q_EMIT activeChanged();
    Q_EMIT stateChanged();
    requestFrame();
}

void TerminalShader::advanceFrame()
{
    if (!active() || !m_window || !m_terminal->isVisible() || !m_window->isExposed())
        return;
    if (!m_animation && !m_framePending)
        return;
    m_framePending = false;
    captureState();
    m_uniforms.frame = qint32(m_nextFrame++);
    Q_EMIT stateChanged();
    if (m_animation)
        requestFrame();
}

void TerminalShader::captureState()
{
    const float time = m_clock.nsecsElapsed() / 1.0e9;
    const float delta = time - m_previousTime;
    m_previousTime = time;
    const qreal ratio = m_window ? m_window->effectiveDevicePixelRatio() : 1;
    auto &u = m_uniforms;
    u.resolution = {float(qCeil(m_terminal->width() * ratio)), float(qCeil(m_terminal->height() * ratio)), 1, time};
    u.timeDelta = delta;
    u.frameRate = delta > 0 ? 1 / delta : 0;
    u.channelTime[0].x = time;
    u.channelResolution[0] = u.resolution;
    const auto now = QDateTime::currentDateTime();
    u.date = {float(now.date().year()), float(now.date().month()), float(now.date().day()),
              float(QTime(0, 0).msecsTo(now.time())) / 1000};
    const bool nativeFocus = m_terminal->hasActiveFocus();
    const int focus = nativeFocus && m_window && m_window->isActive();
    if (focus && !u.focus)
        u.timeFocus = time;
    u.focus = focus;
    u.backgroundColor = vector(m_terminal->backgroundColor());
    u.foregroundColor = vector(m_terminal->foregroundColor());
    // Native selection inverts each cell rather than using QPalette highlights.
    u.selectionForegroundColor = u.backgroundColor;
    u.selectionBackgroundColor = u.foregroundColor;
    for (int index = 0; index < 256; ++index)
        u.palette[index] = vector(m_terminal->_terminalPalette[index]);

    const QPoint position = m_terminal->cursorPosition();
    QColor foreground = m_terminal->foregroundColor(), background = m_terminal->backgroundColor();
    bool visible = false;
    int columns = 1;
    if (position.x() >= 0 && position.x() < m_terminal->_usedColumns
        && position.y() >= 0 && position.y() < m_terminal->_usedLines) {
        // Construction initializes the grid counters before the image buffer.
        // Only sample cells that are present in the current backing storage.
        const auto index = static_cast<std::size_t>(m_terminal->loc(position.x(), position.y()));
        if (index < m_terminal->_image.size()) {
            const auto &cell = m_terminal->_image[index];
            foreground = cell.foregroundColor.color(m_terminal->_colorTable, m_terminal->_terminalPalette);
            background = cell.backgroundColor.color(m_terminal->_colorTable, m_terminal->_terminalPalette);
            visible = cell.rendition & RE_CURSOR;
            if (position.x() + 1 < m_terminal->_usedColumns && index + 1 < m_terminal->_image.size()
                && m_terminal->_image[index + 1].character.isNull())
                columns = 2;
        }
    }
    const QColor color = m_terminal->_cursorColor.isValid() ? m_terminal->_cursorColor : foreground;
    u.cursorColor = vector(color);
    u.cursorText = vector(background);
    u.cursorVisible = visible;
    // Ghostty retains the last rendered cursor while applications hide it.
    if (!visible)
        return;
    const auto properties = m_terminal->_lineProperties.value(position.y(), LINE_DEFAULT);
    const qreal sx = properties & LINE_DOUBLEWIDTH ? 2 : 1;
    const qreal sy = properties & LINE_DOUBLEHEIGHT ? 2 : 1;
    const qreal cw = qRound(m_terminal->_fontWidth), ch = qRound(m_terminal->_fontHeight);
    const qreal cursorHeight = ch - (m_terminal->m_full_cursor_height ? 0 : m_terminal->_lineSpacing - 1);
    QRectF rect(m_terminal->_leftMargin + position.x() * cw,
                m_terminal->_topMargin + position.y() * ch, columns * cw * sx, cursorHeight * sy);
    int style = nativeFocus ? 0 : 1;
    if (m_terminal->_cursorShape == Emulation::KeyboardCursorShape::IBeamCursor) {
        style = 2;
        rect.setLeft(rect.left() - sx / (2 * ratio));
        rect.setWidth(sx / ratio);
    } else if (m_terminal->_cursorShape == Emulation::KeyboardCursorShape::UnderlineCursor) {
        style = 3;
        const qreal bottom = rect.bottom();
        rect.setTop(bottom - sy / (2 * ratio));
        rect.setHeight(sy / ratio);
    } else if (!nativeFocus) {
        rect.adjust(-sx / (2 * ratio), -sy / (2 * ratio), sx / (2 * ratio), sy / (2 * ratio));
    }
    const TerminalShaderVector cursor = {float(rect.x() * ratio), float(u.resolution.y - rect.y() * ratio),
                                         float(rect.width() * ratio), float(rect.height() * ratio)};
    const auto cursorColor = vector(color);
    if (!m_cursorInitialized) {
        u.currentCursor = u.previousCursor = cursor;
        u.currentCursorColor = u.previousCursorColor = cursorColor;
        u.currentCursorStyle = u.previousCursorStyle = style;
        u.timeCursorChange = time;
        m_cursorInitialized = true;
    } else if (!(cursor == u.currentCursor) || !(cursorColor == u.currentCursorColor) || style != u.currentCursorStyle) {
        u.previousCursor = u.currentCursor;
        u.previousCursorColor = u.currentCursorColor;
        u.previousCursorStyle = u.currentCursorStyle;
        u.currentCursor = cursor;
        u.currentCursorColor = cursorColor;
        u.currentCursorStyle = style;
        u.timeCursorChange = time;
    }
}

namespace
{
class EffectMaterial;
class EffectShader final : public QSGMaterialShader
{
public:
    explicit EffectShader(std::shared_ptr<TerminalShaderProgram> program) : m_program(std::move(program))
    {
        setShader(VertexStage, m_program->vertex);
        setShader(FragmentStage, m_program->fragment);
    }
    bool updateUniformData(RenderState &, QSGMaterial *, QSGMaterial *) override;
    void updateSampledImage(RenderState &, int, QSGTexture **, QSGMaterial *, QSGMaterial *) override;
private:
    // The renderer caches shaders by material type. Keep that identity alive
    // with its cached shader, including across reloads and scene invalidation.
    std::shared_ptr<TerminalShaderProgram> m_program;
};

class EffectMaterial final : public QSGMaterial
{
public:
    explicit EffectMaterial(std::shared_ptr<TerminalShaderProgram> program) : program(std::move(program)) { setFlag(Blending); }
    std::shared_ptr<TerminalShaderProgram> program;
    TerminalShaderUniforms uniforms;
    QSGTexture *texture = nullptr;
    QSGMaterialType *type() const override { return &program->type; }
    QSGMaterialShader *createShader(QSGRendererInterface::RenderMode) const override { return new EffectShader(program); }
    int compare(const QSGMaterial *other) const override
    {
        const auto *material = static_cast<const EffectMaterial *>(other);
        if (texture != material->texture)
            return std::less<QSGTexture *>()(texture, material->texture) ? -1 : 1;
        return std::memcmp(&uniforms, &material->uniforms, sizeof(uniforms));
    }
};

bool EffectShader::updateUniformData(RenderState &state, QSGMaterial *material, QSGMaterial *)
{
    auto *data = state.uniformData();
    Q_ASSERT(data->size() >= int(sizeof(TerminalShaderUniforms)));
    const auto *effect = static_cast<EffectMaterial *>(material);
    std::memcpy(data->data(), &effect->uniforms, sizeof(effect->uniforms));
    std::memcpy(data->data(), state.combinedMatrix().constData(), 64);
    const float opacity = state.opacity();
    std::memcpy(data->data() + 64, &opacity, sizeof(opacity));
    return true;
}

void EffectShader::updateSampledImage(RenderState &state, int binding, QSGTexture **texture, QSGMaterial *material, QSGMaterial *)
{
    if (binding == 1) {
        *texture = static_cast<EffectMaterial *>(material)->texture;
        if (*texture) {
            (*texture)->setFiltering(QSGTexture::Linear);
            (*texture)->setHorizontalWrapMode(QSGTexture::ClampToEdge);
            (*texture)->setVerticalWrapMode(QSGTexture::ClampToEdge);
            (*texture)->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
        }
    }
}

class EffectNode final : public QObject, public QSGGeometryNode
{
public:
    explicit EffectNode(std::shared_ptr<TerminalShaderProgram> program)
        : geometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4), material(std::move(program))
    {
        geometry.setDrawingMode(QSGGeometry::DrawTriangleStrip);
        setGeometry(&geometry);
        setMaterial(&material);
        setFlag(UsePreprocess);
    }
    QSGGeometry geometry;
    EffectMaterial material;
    QPointer<QSGTextureProvider> provider;
    void preprocess() override
    {
        auto *texture = provider ? provider->texture() : nullptr;
        if (!texture) {
            geometry.allocate(0);
            markDirty(DirtyGeometry);
            return;
        }
        material.texture = texture;
        if (auto *dynamic = dynamic_cast<QSGDynamicTexture *>(texture))
            dynamic->updateTexture();
    }
};
}

TerminalShaderEffect::TerminalShaderEffect(QQuickItem *parent) : QQuickItem(parent)
{
    setFlag(ItemHasContents);
}

void TerminalShaderEffect::setSource(QQuickItem *source)
{
    if (m_source == source)
        return;
    m_source = source;
    Q_EMIT sourceChanged();
    update();
}

void TerminalShaderEffect::setController(TerminalShader *controller)
{
    if (m_controller == controller)
        return;
    disconnect(m_stateConnection);
    m_controller = controller;
    if (controller)
        m_stateConnection = connect(controller, &TerminalShader::stateChanged, this, &QQuickItem::update);
    Q_EMIT controllerChanged();
    update();
}

QSGNode *TerminalShaderEffect::updatePaintNode(QSGNode *old, UpdatePaintNodeData *)
{
    auto *node = static_cast<EffectNode *>(old);
    auto program = m_controller ? m_controller->program() : nullptr;
    auto *provider = m_source && m_source->isTextureProvider() ? m_source->textureProvider() : nullptr;
    if (m_provider != provider) {
        disconnect(m_textureConnection);
        m_provider = provider;
        if (provider)
            m_textureConnection = connect(provider, &QSGTextureProvider::textureChanged, this, &QQuickItem::update);
    }
    if (!program || !provider || !provider->texture()) {
        delete node;
        return nullptr;
    }
    if (node && (node->material.program != program || node->provider != provider)) {
        delete node;
        node = nullptr;
    }
    if (!node) {
        node = new EffectNode(std::move(program));
        node->provider = provider;
        connect(provider, &QSGTextureProvider::textureChanged, node, [node] { node->markDirty(QSGNode::DirtyMaterial); });
    }
    node->material.uniforms = m_controller->uniforms();
    node->material.texture = provider->texture();
    if (node->geometry.vertexCount() != 4)
        node->geometry.allocate(4);
    QSGGeometry::updateTexturedRectGeometry(&node->geometry, boundingRect(), QRectF(0, 0, 1, 1));
    node->markDirty(QSGNode::DirtyGeometry | QSGNode::DirtyMaterial);
    return node;
}
