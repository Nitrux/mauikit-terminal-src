// SPDX-License-Identifier: GPL-2.0-or-later
#include "TerminalDisplay.h"
#include "Screen.h"
#include "ScreenWindow.h"
#include "LineBlockCharacters.h"

#include <QDataStream>
#include <QFontMetricsF>
#include <QIODevice>
#include <QtMath>
#include <QPainter>
#include <QQuickWindow>
#include <QSGClipNode>
#include <QSGFlatColorMaterial>
#include <QSGGeometryNode>
#include <QSGRectangleNode>
#include <QSGSimpleTextureNode>
#include <QSGTextureMaterial>
#include <QSGMaterialShader>
#include <QVector4D>
#include <cstring>
#include <QSGTextNode>
#include <QSet>
#include <QTextLayout>
#include <cmath>

using namespace Konsole;

namespace
{
void clear(QSGNode *node)
{
    while (auto *child = node->firstChild()) {
        node->removeChildNode(child);
        delete child;
    }
}

struct Row
{
    QVector<Character> cells;
    LineProperty properties = LINE_DEFAULT;
    QSGNode *background = nullptr;
    QSGNode *text = nullptr;
};

class ImageMaterial;

class ImageShader final : public QSGMaterialShader
{
public:
    ImageShader()
    {
        setShaderFileName(VertexStage, QStringLiteral(":/mauikit-terminal/shaders/terminalimage.vert.qsb"));
        setShaderFileName(FragmentStage, QStringLiteral(":/mauikit-terminal/shaders/terminalimage.frag.qsb"));
    }
    bool updateUniformData(RenderState &state, QSGMaterial *material, QSGMaterial *previous) override;
    void updateSampledImage(RenderState &, int, QSGTexture **texture, QSGMaterial *material, QSGMaterial *) override;
};

class ImageMaterial final : public QSGTextureMaterial
{
public:
    QVector4D limits;
    QSGMaterialType *type() const override
    {
        static QSGMaterialType identity;
        return &identity;
    }
    QSGMaterialShader *createShader(QSGRendererInterface::RenderMode) const override { return new ImageShader; }
    int compare(const QSGMaterial *other) const override
    {
        const int textureOrder = QSGTextureMaterial::compare(other);
        if (textureOrder)
            return textureOrder;
        const auto *image = static_cast<const ImageMaterial *>(other);
        for (int component = 0; component < 4; ++component) {
            if (limits[component] != image->limits[component])
                return limits[component] < image->limits[component] ? -1 : 1;
        }
        return 0;
    }
};

bool ImageShader::updateUniformData(RenderState &state, QSGMaterial *material, QSGMaterial *previous)
{
    auto *bytes = state.uniformData();
    Q_ASSERT(bytes->size() >= 96);
    bool changed = false;
    if (!previous || state.isMatrixDirty()) {
        std::memcpy(bytes->data(), state.combinedMatrix().constData(), 64);
        changed = true;
    }
    if (!previous || state.isOpacityDirty()) {
        const float opacity = state.opacity();
        std::memcpy(bytes->data() + 64, &opacity, sizeof(opacity));
        changed = true;
    }
    const auto *image = static_cast<const ImageMaterial *>(material);
    if (!previous || image->limits != static_cast<const ImageMaterial *>(previous)->limits) {
        const float limits[] = {image->limits.x(), image->limits.y(), image->limits.z(), image->limits.w()};
        std::memcpy(bytes->data() + 80, limits, sizeof(limits));
        changed = true;
    }
    return changed;
}

void ImageShader::updateSampledImage(RenderState &state, int binding, QSGTexture **texture, QSGMaterial *material, QSGMaterial *)
{
    if (binding == 1) {
        *texture = static_cast<const ImageMaterial *>(material)->texture();
        (*texture)->setFiltering(QSGTexture::Linear);
        (*texture)->setHorizontalWrapMode(QSGTexture::ClampToEdge);
        (*texture)->setVerticalWrapMode(QSGTexture::ClampToEdge);
        (*texture)->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
    }
}

class TerminalScene : public QSGClipNode
{
public:
    TerminalScene()
    {
        setIsRectangular(true);
        auto *clip = new QSGGeometry(QSGGeometry::defaultAttributes_Point2D(), 4);
        clip->setDrawingMode(QSGGeometry::DrawTriangleStrip);
        QSGGeometry::updateRectGeometry(clip, QRectF());
        setGeometry(clip);
        setFlag(QSGNode::OwnsGeometry);
        for (auto *layer : {&base, &underBackground, &backgrounds, &underText, &text, &overText}) {
            *layer = new QSGNode;
            appendChildNode(*layer);
        }
    }
    ~TerminalScene() override
    {
        // Geometry may refer to textures, so release nodes before their textures.
        clear(this);
        qDeleteAll(textures);
    }
    QSGNode *base, *underBackground, *backgrounds, *underText, *text, *overText;
    QVector<Row> rows;
    QByteArray configuration;
    QHash<qint64, QSGTexture *> textures;
    QSet<qint64> usedTextures;

    QSGTexture *texture(QQuickWindow *window, const QImage &pixels)
    {
        const qint64 key = pixels.cacheKey();
        usedTextures.insert(key);
        auto found = textures.find(key);
        if (found != textures.end())
            return found.value();
        auto *created = window->createTextureFromImage(pixels);
        if (created)
            textures.insert(key, created);
        return created;
    }
};

void rectangle(QQuickWindow *window, QSGNode *parent, const QRectF &rect, const QColor &color)
{
    if (rect.isEmpty() || !color.alpha())
        return;
    auto *node = window->createRectangleNode();
    node->setRect(rect);
    node->setColor(color);
    parent->appendChildNode(node);
}

void segment(QSGNode *parent, QPointF a, QPointF b, qreal thickness, const QColor &color)
{
    const qreal length = std::hypot(b.x() - a.x(), b.y() - a.y());
    if (qFuzzyIsNull(length))
        return;
    const QPointF normal(-(b.y() - a.y()) * thickness / (2 * length), (b.x() - a.x()) * thickness / (2 * length));
    auto *node = new QSGGeometryNode;
    auto *geometry = new QSGGeometry(QSGGeometry::defaultAttributes_Point2D(), 4);
    geometry->setDrawingMode(QSGGeometry::DrawTriangleStrip);
    auto *vertices = geometry->vertexDataAsPoint2D();
    const QPointF points[] = {a + normal, a - normal, b + normal, b - normal};
    for (int i = 0; i < 4; ++i)
        vertices[i].set(points[i].x(), points[i].y());
    auto *material = new QSGFlatColorMaterial;
    material->setColor(color);
    node->setGeometry(geometry);
    node->setMaterial(material);
    node->setFlags(QSGNode::OwnsGeometry | QSGNode::OwnsMaterial);
    parent->appendChildNode(node);
}

void underline(QSGNode *parent, const QRectF &cell, const QFontMetricsF &metrics, qreal baseline,
               quint8 style, QColor color, qreal pixel)
{
    const qreal stroke = qMax(pixel, metrics.lineWidth());
    const qreal y = qMin(cell.bottom() - stroke, baseline + metrics.underlinePos());
    if (style == 1 || style == 2) {
        segment(parent, QPointF(cell.left(), y), QPointF(cell.right(), y), stroke, color);
        if (style == 2)
            segment(parent, QPointF(cell.left(), y - 2 * stroke), QPointF(cell.right(), y - 2 * stroke), stroke, color);
        return;
    }
    if (style == 3) {
        const qreal period = qMax(4 * stroke, cell.width() / 2);
        const qreal step = qMax(pixel, period / 12);
        auto point = [&](qreal x) { return QPointF(x, y - stroke + stroke * std::sin(x * 2 * std::acos(qreal(-1)) / period)); };
        for (qreal x = cell.left(); x < cell.right(); x += step)
            segment(parent, point(x), point(qMin(x + step, cell.right())), stroke, color);
        return;
    }
    const qreal mark = style == 4 ? stroke : 3 * stroke;
    const qreal period = mark + 2 * stroke;
    for (qreal x = std::floor(cell.left() / period) * period; x < cell.right(); x += period) {
        const qreal begin = qMax(x, cell.left());
        const qreal end = qMin(x + mark, cell.right());
        if (end > begin)
            segment(parent, QPointF(begin, y), QPointF(end, y), stroke, color);
    }
}

QString cellText(const Character &cell)
{
    if (!(cell.rendition & RE_EXTENDED_CHAR))
        return QString(cell.character);
    qsizetype count = 0;
    const auto sequence = ExtendedCharTable::instance.lookupExtendedChar(cell.charSequence, count);
    return QString::fromUtf16(reinterpret_cast<const char16_t *>(sequence.data()), count);
}
}

void TerminalDisplay::setInlineImages(const QVector<TerminalImage> &images, qint64 historyLines)
{
    _inlineImages = images;
    _imageHistoryLines = historyLines;
    update();
}

QSGNode *TerminalDisplay::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    auto *scene = static_cast<TerminalScene *>(oldNode);
    if (!window()) {
        delete scene;
        return nullptr;
    }
    if (!scene)
        scene = new TerminalScene;
    if (scene->clipRect() != boundingRect()) {
        scene->setClipRect(boundingRect());
        QSGGeometry::updateRectGeometry(scene->geometry(), boundingRect());
        scene->markDirty(QSGNode::DirtyGeometry);
    }
    const qreal pixel = 1 / window()->effectiveDevicePixelRatio();
    const qreal cw = qRound(_fontWidth), ch = qRound(_fontHeight);
    const QFontMetricsF metrics(font());
    // Synchronization runs with the GUI thread blocked. Snapshot comparisons
    // and glyph interning reads cannot race PTY input or history searches.
    QByteArray configuration;
    QDataStream stream(&configuration, QIODevice::WriteOnly);
    stream << font() << boundingRect() << _leftMargin << _topMargin << cw << ch << pixel
           << _fontAscent << _lineSpacing << _boldIntense << _antialiasText << _bidiEnabled << _drawLineChars
           << _blinking << _cursorBlinking << int(_cursorShape) << _cursorColor << hasActiveFocus()
           << m_full_cursor_height << _opacity << _lineProperties;
    for (const auto &entry : _colorTable)
        stream << entry.color;
    for (const auto &entry : _terminalPalette)
        stream << entry;
    const bool rebuild = scene->configuration != configuration;
    scene->configuration = configuration;
    clear(scene->base);
    QColor baseColor = backgroundColor();
    baseColor.setAlphaF(_opacity);
    rectangle(window(), scene->base, boundingRect(), baseColor);

    // Images use the same viewport origin as ScreenWindow, even while reading
    // bounded or file-backed scrollback. Pixels remain in native image units.
    for (auto *layer : {scene->underBackground, scene->underText, scene->overText})
        clear(layer);
    scene->usedTextures.clear();
    const qint64 firstLine = _screenWindow
        ? _imageHistoryLines - _screenWindow->screen()->getHistLines() + _screenWindow->currentLine() : _imageHistoryLines;
    for (const auto &image : _inlineImages) {
        if (image.cellSize.isEmpty() || image.pixels.isNull())
            continue;
        const qreal scaleX = cw / image.cellSize.width(), scaleY = ch / image.cellSize.height();
        const QRectF target(_leftMargin + image.column * cw + image.offset.x() * scaleX,
                            _topMargin + (image.line - firstLine) * ch + image.offset.y() * scaleY,
                            image.size.width() * scaleX, image.size.height() * scaleY);
        if (!target.intersects(boundingRect()))
            continue;
        const QRect crop = (image.source.isEmpty() ? image.pixels.rect() : image.source).intersected(image.pixels.rect());
        if (crop.isEmpty())
            continue;
        auto *texture = scene->texture(window(), image.pixels);
        if (!texture)
            continue;
        auto *node = new QSGGeometryNode;
        auto *geometry = new QSGGeometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4);
        geometry->setDrawingMode(QSGGeometry::DrawTriangleStrip);
        const qreal width = image.pixels.width(), height = image.pixels.height();
        const QRectF coordinates(crop.x() / width, crop.y() / height, crop.width() / width, crop.height() / height);
        QSGGeometry::updateTexturedRectGeometry(geometry, target, coordinates);
        auto *material = new ImageMaterial;
        material->setTexture(texture);
        material->setFiltering(QSGTexture::Linear);
        material->setFlag(QSGMaterial::Blending);
        // Limit each sample to the crop's pixel centers, while all crops keep
        // sharing the one source texture. The geometry preserves normal UVs.
        material->limits = QVector4D((crop.x() + 0.5) / width, (crop.y() + 0.5) / height,
                                    (crop.x() + crop.width() - 0.5) / width, (crop.y() + crop.height() - 0.5) / height);
        node->setGeometry(geometry);
        node->setMaterial(material);
        node->setFlags(QSGNode::OwnsGeometry | QSGNode::OwnsMaterial);
        QSGNode *layer = image.layer == TerminalImage::BelowBackground ? scene->underBackground
            : image.layer == TerminalImage::BelowText ? scene->underText : scene->overText;
        if (image.archiveEnd >= 0) {
            QRectF bounds = boundingRect();
            bounds.setBottom(qMin(bounds.bottom(), _topMargin + (image.archiveEnd - firstLine) * ch));
            if (bounds.isEmpty()) {
                delete node;
                continue;
            }
            auto *clip = new QSGClipNode;
            clip->setIsRectangular(true);
            clip->setClipRect(bounds);
            auto *geometry = new QSGGeometry(QSGGeometry::defaultAttributes_Point2D(), 4);
            geometry->setDrawingMode(QSGGeometry::DrawTriangleStrip);
            QSGGeometry::updateRectGeometry(geometry, bounds);
            clip->setGeometry(geometry);
            clip->setFlag(QSGNode::OwnsGeometry);
            clip->appendChildNode(node);
            layer->appendChildNode(clip);
        } else {
            layer->appendChildNode(node);
        }
    }

    while (scene->rows.size() > _usedLines) {
        auto row = scene->rows.takeLast();
        scene->backgrounds->removeChildNode(row.background);
        scene->text->removeChildNode(row.text);
        delete row.background;
        delete row.text;
    }
    bool skipDoubleHeight = false;
    for (int y = 0; y < _usedLines && !_image.empty(); ++y) {
        if (y >= scene->rows.size()) {
            Row row;
            row.background = new QSGNode;
            row.text = new QSGNode;
            scene->backgrounds->appendChildNode(row.background);
            scene->text->appendChildNode(row.text);
            scene->rows.append(row);
        }
        auto &row = scene->rows[y];
        QVector<Character> cells;
        cells.reserve(_usedColumns);
        for (int x = 0; x < _usedColumns; ++x)
            cells.append(_image[loc(x, y)]);
        const LineProperty properties = y < _lineProperties.size() ? _lineProperties[y] : LINE_DEFAULT;
        const bool continuation = skipDoubleHeight;
        skipDoubleHeight = !continuation && (properties & LINE_DOUBLEHEIGHT);
        if (!rebuild && row.cells == cells && row.properties == properties)
            continue;
        row.cells = cells;
        row.properties = properties;
        clear(row.background);
        clear(row.text);
        if (continuation)
            continue;
        const qreal sx = properties & LINE_DOUBLEWIDTH ? 2 : 1;
        const qreal sy = properties & LINE_DOUBLEHEIGHT ? 2 : 1;
        auto *transform = new QSGTransformNode;
        QMatrix4x4 matrix;
        matrix.translate(_leftMargin, _topMargin + y * ch);
        matrix.scale(sx, sy);
        transform->setMatrix(matrix);
        row.text->appendChildNode(transform);
        auto *text = window()->createTextNode();
        text->setRenderType(_antialiasText ? QSGTextNode::QtRendering : QSGTextNode::NativeRendering);
        auto *glyphs = new QSGNode;
        glyphs->appendChildNode(text);
        auto *decorations = new QSGNode;
        for (int x = 0; x < cells.size(); ++x) {
            const auto &cell = cells[x];
            if (cell.character.isNull())
                continue;
            const int columns = x + 1 < cells.size() && cells[x + 1].character.isNull() ? 2 : 1;
            const QRectF rect(x * cw / sx, 0, columns * cw, ch);
            QColor foreground = cell.foregroundColor.color(_colorTable, _terminalPalette);
            const QColor background = cell.backgroundColor.color(_colorTable, _terminalPalette);
            if (cell.backgroundExplicit || background != backgroundColor())
                rectangle(window(), row.background, QRectF(_leftMargin + x * cw, _topMargin + y * ch,
                                                           columns * cw * sx, ch * sy), background);
            bool inverted = false;
            const qreal cursorHeight = ch - (m_full_cursor_height ? 0 : _lineSpacing - 1);
            if ((cell.rendition & RE_CURSOR) && !_cursorBlinking) {
                const QColor cursor = _cursorColor.isValid() ? _cursorColor : foreground;
                QRectF cursorRect(rect.left(), rect.top(), rect.width(), cursorHeight);
                if (_cursorShape == Emulation::KeyboardCursorShape::BlockCursor && hasActiveFocus()) {
                    rectangle(window(), transform, cursorRect, cursor);
                    inverted = true;
                } else if (_cursorShape == Emulation::KeyboardCursorShape::BlockCursor) {
                    const QPointF points[] = {cursorRect.topLeft(), cursorRect.topRight(), cursorRect.bottomRight(), cursorRect.bottomLeft(), cursorRect.topLeft()};
                    for (int i = 0; i < 4; ++i)
                        segment(transform, points[i], points[i + 1], pixel, cursor);
                } else if (_cursorShape == Emulation::KeyboardCursorShape::UnderlineCursor) {
                    segment(transform, cursorRect.bottomLeft(), cursorRect.bottomRight(), pixel, cursor);
                } else {
                    segment(transform, cursorRect.topLeft(), cursorRect.bottomLeft(), pixel, cursor);
                }
            }
            if ((_blinking && (cell.rendition & RE_BLINK)) || (cell.rendition & RE_CONCEAL))
                continue;
            if (inverted)
                foreground = background;
            QFont glyphFont = font();
            if ((cell.rendition & RE_BOLD) && _boldIntense) {
                for (auto weight : {QFont::Thin, QFont::Light, QFont::Normal, QFont::Bold, QFont::Black}) {
                    if (weight > font().weight()) {
                        glyphFont.setWeight(weight);
                        break;
                    }
                }
            }
            glyphFont.setItalic((cell.rendition & RE_ITALIC) || font().italic());
            glyphFont.setUnderline(false);
            glyphFont.setStrikeOut(false);
            glyphFont.setOverline(false);
            const QString contents = cellText(cell);
            const auto codepoints = contents.toUcs4();
            const bool procedural = _drawLineChars && !codepoints.isEmpty()
                && (LineBlockCharacters::canDraw(codepoints.front()) || LineBlockCharacters::isLegacyComputingSymbol(codepoints.front()));
            if (procedural) {
                // Keep MauiKit's procedural box/block shapes. Only changed
                // glyphs are rasterized; the scene graph composites textures.
                const QSize pixels(qCeil(rect.width() / pixel), qCeil(rect.height() / pixel));
                QImage sprite(pixels, QImage::Format_ARGB32_Premultiplied);
                sprite.setDevicePixelRatio(1 / pixel);
                sprite.fill(Qt::transparent);
                QPainter painter(&sprite);
                painter.setPen(foreground);
                drawLineCharString(painter, 0, 0, contents, &cell);
                painter.end();
                auto *textureNode = new QSGSimpleTextureNode;
                auto *texture = window()->createTextureFromImage(sprite);
                if (texture) {
                    textureNode->setTexture(texture);
                    textureNode->setOwnsTexture(true);
                    textureNode->setRect(rect);
                    glyphs->appendChildNode(textureNode);
                } else {
                    delete textureNode;
                }
            }
            QTextLayout layout((_bidiEnabled ? QString() : QString(QChar(0x202d))) + contents, glyphFont);
            QTextOption option;
            option.setTextDirection(Qt::LeftToRight);
            option.setWrapMode(QTextOption::NoWrap);
            layout.setTextOption(option);
            layout.beginLayout();
            auto line = layout.createLine();
            if (line.isValid())
                line.setLineWidth(rect.width());
            layout.endLayout();
            if (line.isValid() && !procedural) {
                // Add each cell group at its existing grid position. Qt shares
                // glyph textures and batches geometry within the row text node.
                text->setColor(foreground);
                text->addTextLayout(QPointF(rect.left(), _fontAscent + _lineSpacing / 2 - line.ascent()), &layout);
            }
            const qreal baseline = _fontAscent + _lineSpacing / 2;
            quint8 decoration = cell.underlineStyle;
            if (!decoration && ((cell.rendition & RE_UNDERLINE) || font().underline()))
                decoration = 1;
            if (decoration)
                underline(decorations, rect, metrics, baseline, decoration,
                          (inverted || cell.underlineUsesForeground) ? foreground : cell.underlineColor.color(_colorTable, _terminalPalette), pixel);
            if ((cell.rendition & RE_STRIKEOUT) || font().strikeOut())
                segment(decorations, QPointF(rect.left(), baseline - metrics.strikeOutPos()), QPointF(rect.right(), baseline - metrics.strikeOutPos()), qMax(pixel, metrics.lineWidth()), foreground);
            if ((cell.rendition & RE_OVERLINE) || font().overline())
                segment(decorations, rect.topLeft(), rect.topRight(), qMax(pixel, metrics.lineWidth()), foreground);
        }
        transform->appendChildNode(glyphs);
        transform->appendChildNode(decorations);
    }
    for (auto i = scene->textures.begin(); i != scene->textures.end();) {
        if (!scene->usedTextures.contains(i.key())) {
            delete i.value();
            i = scene->textures.erase(i);
        } else {
            ++i;
        }
    }
    return scene;
}
