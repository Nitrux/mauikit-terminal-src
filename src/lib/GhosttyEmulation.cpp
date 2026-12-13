// SPDX-FileCopyrightText: 2026 Uri Herrera <uri_herrera@nxos.org>
// SPDX-FileCopyrightText: 2007-2008 Robert Knight <robertknight@gmail.com>
// SPDX-FileCopyrightText: 1997, 1998 Lars Doelle <lars.doelle@on-line.de>
// SPDX-License-Identifier: GPL-2.0-or-later AND LGPL-2.1-only

#include "GhosttyEmulation.h"
#include "Screen.h"

#include <QDebug>
#include <QGuiApplication>
#ifdef Q_OS_LINUX
#include <linux/input-event-codes.h>
#endif
#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

using namespace Konsole;

namespace
{
void require(GhosttyResult result)
{
    if (result != GHOSTTY_SUCCESS)
        qFatal("libghostty-vt operation failed (%d)", int(result));
}

CharacterColor color(const GhosttyStyleColor &value, int defaultColor)
{
    switch (value.tag) {
    case GHOSTTY_STYLE_COLOR_PALETTE:
        return CharacterColor(value.value.palette < 16 ? COLOR_SPACE_SYSTEM : COLOR_SPACE_256, value.value.palette);
    case GHOSTTY_STYLE_COLOR_RGB:
        return CharacterColor(COLOR_SPACE_RGB, (value.value.rgb.r << 16) | (value.value.rgb.g << 8) | value.value.rgb.b);
    default:
        return CharacterColor(COLOR_SPACE_DEFAULT, defaultColor);
    }
}

Character character(GhosttyCell raw, const GhosttyStyle &style, const std::vector<uint32_t> &grapheme)
{
    Character result;
    result.foregroundColor = color(style.fg_color, DEFAULT_FORE_COLOR);
    result.backgroundColor = color(style.bg_color, DEFAULT_BACK_COLOR);
    GhosttyCellContentTag tag{};
    require(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_CONTENT_TAG, &tag));
    if (tag == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE) {
        GhosttyColorPaletteIndex index{};
        require(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_PALETTE, &index));
        result.backgroundColor = CharacterColor(index < 16 ? COLOR_SPACE_SYSTEM : COLOR_SPACE_256, index);
    } else if (tag == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) {
        GhosttyColorRgb rgb{};
        require(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_RGB, &rgb));
        result.backgroundColor = CharacterColor(COLOR_SPACE_RGB, (rgb.r << 16) | (rgb.g << 8) | rgb.b);
    }
    result.backgroundExplicit = style.bg_color.tag != GHOSTTY_STYLE_COLOR_NONE
        || tag == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE || tag == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB
        || (style.flags & GHOSTTY_STYLE_FLAG_INVERSE);
    if (style.flags & GHOSTTY_STYLE_FLAG_BOLD) result.rendition |= RE_BOLD;
    if (style.flags & GHOSTTY_STYLE_FLAG_ITALIC) result.rendition |= RE_ITALIC;
    if (style.flags & GHOSTTY_STYLE_FLAG_FAINT) result.rendition |= RE_FAINT;
    if (style.flags & GHOSTTY_STYLE_FLAG_BLINK) result.rendition |= RE_BLINK;
    result.underlineStyle = GHOSTTY_STYLE_UNDERLINE(style);
    result.underlineUsesForeground = style.underline_color.tag == GHOSTTY_STYLE_COLOR_NONE;
    result.underlineColor = color(style.underline_color, DEFAULT_FORE_COLOR);
    if (result.underlineStyle) result.rendition |= RE_UNDERLINE;
    if (style.flags & GHOSTTY_STYLE_FLAG_STRIKETHROUGH) result.rendition |= RE_STRIKEOUT;
    if (style.flags & GHOSTTY_STYLE_FLAG_OVERLINE) result.rendition |= RE_OVERLINE;
    if (style.flags & GHOSTTY_STYLE_FLAG_INVERSE)
        std::swap(result.foregroundColor, result.backgroundColor);
    if (style.flags & GHOSTTY_STYLE_FLAG_INVISIBLE)
        result.foregroundColor = result.backgroundColor;

    // Kitty virtual image placeholders carry protocol metadata, not text.
    if (!grapheme.empty() && grapheme.front() == 0x10eeee)
        result.rendition |= RE_CONCEAL;

    GhosttyCellWide wide{};
    require(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide));
    if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL) {
        result.character = QChar(0);
    } else if (wide != GHOSTTY_CELL_WIDE_SPACER_HEAD && !grapheme.empty()) {
        const QString text = QString::fromUcs4(reinterpret_cast<const char32_t *>(grapheme.data()), grapheme.size());
        if (text.size() == 1) {
            result.character = text.front();
        } else if (!text.isEmpty()) {
            result.character = text.front();
            result.charSequence = ExtendedCharTable::instance.createExtendedChar(text.utf16(), text.size());
            result.rendition |= RE_EXTENDED_CHAR;
        }
    }
    return result;
}
}

GhosttyEmulation::GhosttyEmulation()
{
    initializeImages();
    require(ghostty_terminal_new(nullptr, &_terminal, _primaryScreen->getColumns(), _primaryScreen->getLines()));
    require(ghostty_render_state_new(nullptr, &_renderState));
    require(ghostty_render_state_row_iterator_new(nullptr, &_rows));
    require(ghostty_render_state_row_cells_new(nullptr, &_cells));
    require(ghostty_key_encoder_new(nullptr, &_keyEncoder));
    require(ghostty_key_event_new(nullptr, &_keyEvent));
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_USERDATA, this));
    const auto write = +[](GhosttyTerminal, void *context, const uint8_t *bytes, size_t length) {
        auto self = static_cast<GhosttyEmulation *>(context);
        const QByteArray response = QByteArray::fromRawData(reinterpret_cast<const char *>(bytes), qsizetype(length));
        if (!self->observeImageResponse(response))
            Q_EMIT self->sendData(reinterpret_cast<const char *>(bytes), int(length));
    };
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_WRITE_PTY, reinterpret_cast<const void *>(write)));
    const auto bell = +[](GhosttyTerminal, void *context) {
        Q_EMIT static_cast<GhosttyEmulation *>(context)->stateSet(NOTIFYBELL);
    };
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_BELL, reinterpret_cast<const void *>(bell)));
    const auto title = +[](GhosttyTerminal terminal, void *context) {
        GhosttyString value{};
        require(ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_TITLE, &value));
        Q_EMIT static_cast<GhosttyEmulation *>(context)->titleChanged(2,
            QString::fromUtf8(reinterpret_cast<const char *>(value.ptr), value.len));
    };
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_TITLE_CHANGED, reinterpret_cast<const void *>(title)));
    const auto unknown = +[](GhosttyTerminal, void *context, const GhosttyTerminalUnknownSequence *sequence) {
        if (sequence->tag != GHOSTTY_TERMINAL_UNKNOWN_SEQUENCE_OSC || sequence->value.osc.truncated)
            return;
        const auto content = sequence->value.osc.content;
        const QByteArray bytes(reinterpret_cast<const char *>(content.ptr), content.len);
        const auto separator = bytes.indexOf(';');
        if (separator < 0)
            return;
        bool valid = false;
        const int attribute = bytes.first(separator).toInt(&valid);
        if (valid)
            Q_EMIT static_cast<GhosttyEmulation *>(context)->titleChanged(attribute, QString::fromUtf8(bytes.sliced(separator + 1)));
    };
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_UNKNOWN_SEQUENCE, reinterpret_cast<const void *>(unknown)));
    const size_t unknownLimit = 4096;
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_UNKNOWN_MAX_BYTES, &unknownLimit));
    const auto resetCallback = +[](GhosttyTerminal, void *context) {
        auto self = static_cast<GhosttyEmulation *>(context);
        self->_heldHistory.clear();
        self->_screenImages[0].clear();
        self->_screenImages[1].clear();
        self->_archivedLines = 0;
        self->_numberedImageIds[0].clear();
        self->_numberedImageIds[1].clear();
        self->_imageParents[0].clear();
        self->_imageParents[1].clear();
        self->_liveImagePlacements[0].clear();
        self->_liveImagePlacements[1].clear();
        self->_imagePlacementCountsBefore.clear();
        self->_imagePlacementInfo[0].clear();
        self->_imageChunkHeader[0].clear();
        self->_imageChunkQuiet[0] = 0;
        self->_imagePlacementInfo[1].clear();
        self->_imageChunkHeader[1].clear();
        self->_imageChunkQuiet[1] = 0;
        self->_imageReplyActive = false;
        self->Emulation::clearHistory();
    };
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_RESET, reinterpret_cast<const void *>(resetCallback)));
    const auto resize = +[](GhosttyTerminal, void *context, const GhosttyTerminalResizeWindow *request) {
        if (request->tag != GHOSTTY_TERMINAL_RESIZE_WINDOW_GRID)
            return;
        auto self = static_cast<GhosttyEmulation *>(context);
        const QSize current = self->imageSize();
        const auto grid = request->value.grid;
        const QSize requested(grid.columns ? grid.columns : current.width(), grid.rows ? grid.rows : current.height());
        QMetaObject::invokeMethod(self, [self, requested] { Q_EMIT self->imageResizeRequest(requested); }, Qt::QueuedConnection);
    };
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_RESIZE_WINDOW, reinterpret_cast<const void *>(resize)));
    _holdTimer.setSingleShot(true);
    connect(&_holdTimer, &QTimer::timeout, this, &GhosttyEmulation::endRenderHold);
    const auto hold = +[](GhosttyTerminal, void *context, bool held) {
        auto self = static_cast<GhosttyEmulation *>(context);
        if (held && !self->_renderHeld) {
            // Capture and publish the frame before later bytes in this write.
            self->flushHeldHistory();
            self->updateImage();
            self->setOutputUpdatesEnabled(false);
            self->_renderHeld = true;
            self->_holdTimer.start(150);
        } else if (!held) {
            self->_renderHeld = false;
            self->_holdTimer.stop();
            self->setOutputUpdatesEnabled(true);
        }
    };
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_RENDER_HOLD, reinterpret_cast<const void *>(hold)));
    // MauiKit owns the scrollback, including its file-backed unlimited mode.
    const size_t unlimited = std::numeric_limits<size_t>::max();
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &unlimited));
    const bool pullHistory = false;
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_RESIZE_PULL_SCROLLBACK, &pullHistory));
    const uint64_t imageLimit = 64 * 1024 * 1024;
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_STORAGE_LIMIT, &imageLimit));
    require(ghostty_render_state_image_iterator_new(nullptr, &_imageIterator));
    require(ghostty_kitty_graphics_placement_iterator_new(nullptr, &_storagePlacements));
    _imageClock.start();
    _imageTimer.setSingleShot(true);
    connect(&_imageTimer, &QTimer::timeout, this, [this] {
        updateImage();
        bufferedUpdate();
    });
    setCodec(LocaleCodec);
    updateImage();
}

GhosttyEmulation::~GhosttyEmulation()
{
    if (_imageVerifier)
        ghostty_terminal_free(_imageVerifier);
    ghostty_kitty_graphics_placement_iterator_free(_storagePlacements);
    ghostty_render_state_image_iterator_free(_imageIterator);
    ghostty_key_event_free(_keyEvent);
    ghostty_key_encoder_free(_keyEncoder);
    ghostty_render_state_row_cells_free(_cells);
    ghostty_render_state_row_iterator_free(_rows);
    ghostty_render_state_free(_renderState);
    ghostty_terminal_free(_terminal);
}

bool GhosttyEmulation::modeEnabled(GhosttyMode mode) const
{
    GhosttyTerminalModeConfig config{mode, false};
    return ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_MODE, &config) == GHOSTTY_SUCCESS && config.value;
}

bool GhosttyEmulation::alternateScreen() const
{
    GhosttyTerminalScreen screen{};
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen));
    return screen == GHOSTTY_TERMINAL_SCREEN_ALTERNATE;
}

void GhosttyEmulation::receiveData(const char *text, int length)
{
    if (length <= 0)
        return;
    Q_EMIT stateSet(NOTIFYACTIVITY);
    // Let libghostty preserve incomplete UTF-8. Transcode other configured codecs
    // through the existing streaming decoder, so their public API keeps working.
    writeUtf8(utf8() ? QByteArray(text, length) : _decoder->toUnicode(text, length).toUtf8());
    flushHeldHistory();
    updateImage();
    bufferedUpdate();
    for (int i = 0; i + 3 < length; ++i) {
        if (text[i] == '\030' && std::memcmp(text + i + 1, "B00", 3) == 0)
            Q_EMIT zmodemDetected();
    }
}

void GhosttyEmulation::writeUtf8(const QByteArray &bytes)
{
    qsizetype offset = 0;
    while (offset < bytes.size()) {
        const qsizetype start = offset;
        if (_atGround && uint8_t(bytes[offset]) >= 0x20 && bytes[offset] != '\x7f') {
            // Batch printable runs. Control sequences are fed separately so no
            // primary history is lost if one PTY read enters and leaves the alt screen.
            while (offset < bytes.size() && uint8_t(bytes[offset]) >= 0x20 && bytes[offset] != '\x7f')
                ++offset;
            ghostty_terminal_vt_write(_terminal, reinterpret_cast<const uint8_t *>(bytes.constData() + start), offset - start);
        } else {
            const char byte = bytes[offset];
            observeImageByte(byte);
            if (byte == '\033')
                _sequence.clear();
            // Leading zeroes do not increase a CSI parameter's numeric value.
            // Normalize them while collecting so valid long forms cannot bypass
            // the bounded observer buffer.
            if ((uint8_t(byte) >= 0x20 || byte == '\033')
                && !(byte == '0' && (_sequence == "\033[" || _sequence == "\033[?")) && _sequence.size() < 64)
                _sequence += byte;
            ghostty_terminal_vt_write(_terminal, reinterpret_cast<const uint8_t *>(bytes.constData() + offset), 1);
            ++offset;
        }
        require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_VT_GROUND, &_atGround));
        if (_atGround) {
            applyArchivedImageCommand();
            // ED 3 must clear the archived scrollback too. The VT parser remains
            // entirely in libghostty; this observes the storage-side operation.
            observeSequence();
            _sequence.clear();
        }
        archiveHistory();
        if (_atGround && _clearRequested) {
            _clearRequested = false;
            clearEntireScreen();
        }
    }
}

void GhosttyEmulation::observeSequence()
{
    if (alternateScreen())
        return;
    QByteArray sequence;
    for (const char byte : _sequence) {
        if (uint8_t(byte) >= 0x20 || byte == '\033')
            sequence += byte;
    }
    if (!sequence.startsWith("\033[") || !sequence.endsWith('J'))
        return;
    auto parameter = sequence.sliced(2, sequence.size() - 3);
    if (parameter.startsWith('?'))
        parameter.remove(0, 1);
    if (parameter.isEmpty() || std::any_of(parameter.cbegin(), parameter.cend(), [](char c) { return c < '0' || c > '9'; }))
        return;
    bool valid = false;
    if (parameter.toUInt(&valid) == 3 && valid) {
        _heldHistory.clear();
        _screenImages[0].clear();
        _archivedLines = 0;
        Emulation::clearHistory();
    }
}

void GhosttyEmulation::flushHeldHistory()
{
    if (_renderHeld)
        return;
    for (const auto &row : _heldHistory)
        _primaryScreen->appendExternalHistory(row.cells, row.properties);
    _heldHistory.clear();
}

void GhosttyEmulation::endRenderHold()
{
    GhosttyTerminalModeConfig mode{GHOSTTY_MODE_SYNCHRONIZED_OUTPUT, false};
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_MODE, &mode));
    _renderHeld = false;
    _holdTimer.stop();
    setOutputUpdatesEnabled(true);
    flushHeldHistory();
    updateImage();
    bufferedUpdate();
}

QVector<Character> GhosttyEmulation::historyRow(uint32_t y, LineProperty &properties) const
{
    uint16_t columns = 0;
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_COLS, &columns));
    GhosttyPoint point{};
    point.tag = GHOSTTY_POINT_TAG_HISTORY;
    point.value.coordinate = {0, y};
    GhosttyGridRef reference{};
    require(ghostty_terminal_grid_ref(_terminal, point, &reference));
    GhosttyRow row{};
    require(ghostty_grid_ref_row(&reference, &row));
    bool wrapped = false;
    require(ghostty_row_get(row, GHOSTTY_ROW_DATA_WRAP, &wrapped));
    properties = wrapped ? LINE_WRAPPED : LINE_DEFAULT;
    QVector<Character> cells(columns);
    for (uint16_t x = 0; x < columns; ++x) {
        reference.x = x;
        GhosttyCell raw{};
        GhosttyStyle style{};
        require(ghostty_grid_ref_cell(&reference, &raw));
        require(ghostty_grid_ref_style(&reference, &style));
        size_t count = 0;
        auto result = ghostty_grid_ref_graphemes(&reference, nullptr, 0, &count);
        if (result != GHOSTTY_OUT_OF_SPACE)
            require(result);
        std::vector<uint32_t> text(count);
        if (count)
            require(ghostty_grid_ref_graphemes(&reference, text.data(), text.size(), &count));
        cells[x] = character(raw, style, text);
    }
    // Retain meaningful trailing spaces on wrapped rows, but avoid padding each
    // archived line out to the viewport width in the file-backed history.
    if (!wrapped) {
        while (!cells.isEmpty() && cells.back() == Character())
            cells.removeLast();
    }
    return cells;
}

void GhosttyEmulation::discardGhosttyHistory()
{
    const size_t zero = 0;
    const size_t unlimited = std::numeric_limits<size_t>::max();
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &zero));
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &unlimited));
    discardImageHistoryPlacements();
}

void GhosttyEmulation::archiveHistory()
{
    if (alternateScreen())
        return;
    size_t rows = 0;
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &rows));
    for (size_t y = 0; y < rows; ++y) {
        LineProperty properties = LINE_DEFAULT;
        const auto cells = historyRow(y, properties);
        if (_renderHeld)
            _heldHistory.push_back({cells, properties});
        else {
            flushHeldHistory();
            _primaryScreen->appendExternalHistory(cells, properties);
        }
    }
    if (rows) {
        // Capture placements before removing Ghostty scrollback. Their line
        // coordinates must follow MauiKit history, including bounded history.
        require(ghostty_render_state_update(_renderState, _terminal));
        _archivedLines += rows;
        updateInlineImages();
        discardGhosttyHistory();
    }
}

void GhosttyEmulation::updateImage()
{
    if (_renderHeld)
        return;
    tickInlineImages();
    require(ghostty_render_state_update(_renderState, _terminal));
    require(ghostty_render_state_get(_renderState, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &_rows));
    GhosttyRenderStateColors colors = GHOSTTY_INIT_SIZED(GhosttyRenderStateColors);
    require(ghostty_render_state_get(_renderState, GHOSTTY_RENDER_STATE_DATA_COLORS, &colors));
    const QColor foreground(colors.foreground.r, colors.foreground.g, colors.foreground.b);
    const QColor background(colors.background.r, colors.background.g, colors.background.b);
    QList<QColor> palette;
    palette.reserve(256);
    for (const auto &color : colors.palette)
        palette.append(QColor(color.r, color.g, color.b));
    if (_foreground != foreground || _background != background || _palette != palette) {
        _foreground = foreground;
        _background = background;
        _palette = palette;
        Q_EMIT colorsChanged(foreground, background, palette);
    }
    uint16_t columns = 0;
    uint16_t rows = 0;
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_COLS, &columns));
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_ROWS, &rows));
    QVector<QVector<Character>> image(rows, QVector<Character>(columns));
    QVector<LineProperty> properties(rows, LINE_DEFAULT);
    int y = 0;
    while (ghostty_render_state_row_iterator_next(_rows) && y < rows) {
        GhosttyRow row{};
        require(ghostty_render_state_row_get(_rows, GHOSTTY_RENDER_STATE_ROW_DATA_RAW, &row));
        bool wrapped = false;
        require(ghostty_row_get(row, GHOSTTY_ROW_DATA_WRAP, &wrapped));
        properties[y] = wrapped ? LINE_WRAPPED : LINE_DEFAULT;
        require(ghostty_render_state_row_get(_rows, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &_cells));
        int x = 0;
        while (ghostty_render_state_row_cells_next(_cells) && x < columns) {
            GhosttyCell raw{};
            GhosttyStyle style{};
            require(ghostty_render_state_row_cells_get(_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw));
            require(ghostty_render_state_row_cells_get(_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &style));
            uint32_t count = 0;
            require(ghostty_render_state_row_cells_get(_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_LEN, &count));
            std::vector<uint32_t> text(count);
            if (count) {
                GhosttyCodepointBuffer buffer{text.data(), text.size(), 0};
                require(ghostty_render_state_row_cells_get(_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_BUF, &buffer));
            }
            image[y][x++] = character(raw, style, text);
        }
        ++y;
    }
    GhosttyRenderStateCursor cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    require(ghostty_render_state_get(_renderState, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cursor));
    uint16_t cursorX = 0;
    uint16_t cursorY = 0;
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_CURSOR_X, &cursorX));
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_CURSOR_Y, &cursorY));
    setScreen(alternateScreen() ? 1 : 0);
    _currentScreen->setExternalImage(image, properties, columns, QPoint(cursorX, cursorY), cursor.visible,
                                     modeEnabled(GHOSTTY_MODE_REVERSE_COLORS));
    const auto shape = cursor.visual_style == GHOSTTY_CURSOR_STYLE_BAR ? KeyboardCursorShape::IBeamCursor
        : cursor.visual_style == GHOSTTY_CURSOR_STYLE_UNDERLINE ? KeyboardCursorShape::UnderlineCursor
        : KeyboardCursorShape::BlockCursor;
    if (shape != _cursorShape || cursor.blinking != _cursorBlinking) {
        _cursorShape = shape;
        _cursorBlinking = cursor.blinking;
        Q_EMIT cursorChanged(shape, cursor.blinking);
    }
    bool mouse = false;
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_MOUSE_TRACKING, &mouse));
    if (mouse != programUsesMouse())
        Q_EMIT programUsesMouseChanged(mouse);
    const bool paste = modeEnabled(GHOSTTY_MODE_BRACKETED_PASTE);
    if (paste != programBracketedPasteMode())
        Q_EMIT programBracketedPasteModeChanged(paste);
    updateInlineImages();
    require(ghostty_render_state_clean(_renderState));
}

void GhosttyEmulation::setImageSize(int lines, int columns)
{
    if (lines < 1 || columns < 1 || lines > std::numeric_limits<uint16_t>::max() || columns > std::numeric_limits<uint16_t>::max()
        || imageSize() == QSize(columns, lines))
        return;
    require(ghostty_terminal_resize(_terminal, columns, lines, _cellSize.width(), _cellSize.height()));
    archiveHistory();
    flushHeldHistory();
    updateImage();
    Q_EMIT imageSizeChanged(lines, columns);
    bufferedUpdate();
}

void GhosttyEmulation::clearHistory()
{
    _heldHistory.clear();
    _screenImages[0].clear();
    _archivedLines = 0;
    Emulation::clearHistory();
    discardGhosttyHistory();
    updateImage();
    bufferedUpdate();
}

void GhosttyEmulation::clearEntireScreen()
{
    // Queue out-of-band VT until the parser is between sequences.
    if (!_atGround) {
        _clearRequested = true;
        return;
    }
    if (_renderHeld)
        endRenderHold();
    updateImage();
    const bool primary = !alternateScreen();
    const auto savedImages = _screenImages[primary ? 0 : 1];
    _currentScreen->clearEntireScreen();
    if (primary)
        _archivedLines += _currentScreen->getLines() - 1;
    const QByteArray clear("\033[2J");
    ghostty_terminal_vt_write(_terminal, reinterpret_cast<const uint8_t *>(clear.constData()), clear.size());
    discardGhosttyHistory();
    if (primary) {
        _screenImages[0].clear();
        for (auto image : savedImages) {
            const qint64 available = (_archivedLines - image.line) * image.cellSize.height() - image.offset.y();
            if (available <= 0)
                continue;
            image.archiveEnd = image.archiveEnd < 0 ? _archivedLines : qMin(image.archiveEnd, _archivedLines);
            // CSI 2J may free live image storage. The externally archived
            // placement must still accompany the text that was just saved.
            image.detached = true;
            _screenImages[0].append(std::move(image));
        }
    }
    updateImage();
    bufferedUpdate();
}

void GhosttyEmulation::reset()
{
    // Cancel an unfinished input sequence as well as resetting terminal state.
    const uint8_t cancel = 0x18;
    ghostty_terminal_vt_write(_terminal, &cancel, 1);
    ghostty_terminal_reset(_terminal);
    _screenImages[0].clear();
    _screenImages[1].clear();
    _archivedLines = 0;
    _numberedImageIds[0].clear();
    _numberedImageIds[1].clear();
    _imageParents[0].clear();
    _imageParents[1].clear();
    _liveImagePlacements[0].clear();
    _liveImagePlacements[1].clear();
    _imagePlacementCountsBefore.clear();
    _imagePlacementInfo[0].clear();
    _imageChunkHeader[0].clear();
    _imageChunkQuiet[0] = 0;
    _imagePlacementInfo[1].clear();
    _imageChunkHeader[1].clear();
    _imageChunkQuiet[1] = 0;
    _imageReplyActive = false;
    _renderHeld = false;
    _holdTimer.stop();
    setOutputUpdatesEnabled(true);
    _heldHistory.clear();
    _sequence.clear();
    _imageHeader.clear();
    _completedImageHeader.clear();
    _imageCommandState = 0;
    _imageCommandBegun = false;
    _imagePayloadSeen = false;
    _imageValidatePayload = false;
    _imageValidateInitiation = false;
    _imagePayloadAccepted = true;
    _completedImageAccepted = true;
    _atGround = true;
    _clearRequested = false;
    setCodec(LocaleCodec);
    updateImage();
    bufferedUpdate();
}

void GhosttyEmulation::setColors(std::span<const ColorEntry> colors)
{
    const auto rgb = [](const QColor &value) { return GhosttyColorRgb{uint8_t(value.red()), uint8_t(value.green()), uint8_t(value.blue())}; };
    const auto foreground = rgb(colors[DEFAULT_FORE_COLOR].color);
    const auto background = rgb(colors[DEFAULT_BACK_COLOR].color);
    GhosttyColorRgb palette[256]{};
    require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_COLOR_PALETTE_DEFAULT, palette));
    for (int index = 0; index < 16; ++index)
        palette[index] = rgb(colors[2 + index % 8 + (index >= 8 ? BASE_COLORS : 0)].color);
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &foreground));
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &background));
    require(ghostty_terminal_set(_terminal, GHOSTTY_TERMINAL_OPT_COLOR_PALETTE, palette));
    _palette.clear(); // Publish effective overrides even when only defaults changed.
    updateImage();
    bufferedUpdate();
}

void GhosttyEmulation::setMode(int mode)
{
    _currentScreen->setMode(mode);
}

void GhosttyEmulation::resetMode(int mode)
{
    _currentScreen->resetMode(mode);
}

void GhosttyEmulation::sendString(const char *text, int length)
{
    if (length < 0)
        length = std::strlen(text);
    Q_EMIT sendData(text, length);
}

void GhosttyEmulation::focusLost()
{
    if (modeEnabled(GHOSTTY_MODE_FOCUS_EVENT))
        sendString("\033[O");
}

void GhosttyEmulation::focusGained()
{
    if (modeEnabled(GHOSTTY_MODE_FOCUS_EVENT))
        sendString("\033[I");
}

void GhosttyEmulation::sendMouseEvent(int cb, int cx, int cy, int eventType)
{
    if (cx < 1 || cy < 1)
        return;
    bool reporting = false;
    if (ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_MOUSE_TRACKING, &reporting) != GHOSTTY_SUCCESS || !reporting)
        return;

    // With the exception of the 1006 mode, button release is encoded in cb.
    // Note that if multiple extensions are enabled, the 1006 is used, so it's okay to check for only that.
    if (eventType == 2 && !modeEnabled(GHOSTTY_MODE_MOUSE_FORMAT_SGR))
        cb = 3;

    // normal buttons are passed as 0x20 + button,
    // mouse wheel (buttons 4,5) as 0x5c + button
    if (cb >= 4)
        cb += 0x3c;

    // Mouse motion handling
    if ((modeEnabled(GHOSTTY_MODE_MOUSE_EVENT_BUTTON) || modeEnabled(GHOSTTY_MODE_MOUSE_EVENT_ANY)) && eventType == 1)
        cb += 0x20; // add 32 to signify motion event

    char command[64];
    command[0] = '\0';
    // Check the extensions in decreasing order of preference. Encoding the release event above assumes that 1006 comes first.
    if (modeEnabled(GHOSTTY_MODE_MOUSE_FORMAT_SGR)) {
        snprintf(command, sizeof(command), "\033[<%d;%d;%d%c", cb, cx, cy, eventType == 2 ? 'm' : 'M');
    } else if (modeEnabled(GHOSTTY_MODE_MOUSE_FORMAT_URXVT)) {
        snprintf(command, sizeof(command), "\033[%d;%d;%dM", cb + 0x20, cx, cy);
    } else if (modeEnabled(GHOSTTY_MODE_MOUSE_FORMAT_UTF8)) {
        if (cx <= 2015 && cy <= 2015) {
            // The xterm extension uses UTF-8 (up to 2 bytes) to encode
            // coordinate+32, no matter what the locale is. We could easily
            // convert manually, but QString can also do it for us.
            QChar coords[2];
            coords[0] = QChar(cx + 0x20);
            coords[1] = QChar(cy + 0x20);
            QString coordsStr = QString(coords, 2);
            QByteArray utf8 = coordsStr.toUtf8();
            snprintf(command, sizeof(command), "\033[M%c%s", cb + 0x20, utf8.constData());
        }
    } else if (cx <= 223 && cy <= 223) {
        snprintf(command, sizeof(command), "\033[M%c%c%c", cb + 0x20, cx + 0x20, cy + 0x20);
    }

    sendString(command);
}

void GhosttyEmulation::sendText(const QString &text)
{
    if (!text.isEmpty()) {
        QKeyEvent event(QEvent::KeyPress, 0, Qt::NoModifier, text);
        sendKeyEvent(&event, false); // expose as a big fat keypress event
    }
}
void GhosttyEmulation::sendKeyEvent(QKeyEvent *origEvent, bool fromPaste)
{
    QKeyEvent *event = origEvent;
    if (event->type() == QEvent::KeyRelease) {
        uint8_t flags = 0;
        require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_KITTY_KEYBOARD_FLAGS, &flags));
        if (flags & GHOSTTY_KITTY_KEY_REPORT_EVENTS) {
            const auto encoded = encodeKey(*event);
            Q_EMIT sendData(encoded.constData(), encoded.size());
        }
        return;
    }
    Qt::KeyboardModifiers modifiers = event->modifiers();
    KeyboardTranslator::States states = KeyboardTranslator::NoState;

    // get current states
    if (modeEnabled(GHOSTTY_MODE_LINEFEED))
        states |= KeyboardTranslator::NewLineState;
    states |= KeyboardTranslator::AnsiState;
    if (modeEnabled(GHOSTTY_MODE_CURSOR_KEYS))
        states |= KeyboardTranslator::CursorKeysState;
    if (alternateScreen())
        states |= KeyboardTranslator::AlternateScreenState;
    if (modeEnabled(GHOSTTY_MODE_KEYPAD_KEYS) && (modifiers & Qt::KeypadModifier))
        states |= KeyboardTranslator::ApplicationKeypadState;

    // check flow control state
    if (modifiers & KeyboardTranslator::CTRL_MOD) {
        switch (event->key()) {
        case Qt::Key_S:
            Q_EMIT flowControlKeyPressed(true);
            break;
        case Qt::Key_Q:
        case Qt::Key_C: // cancel flow control
            Q_EMIT flowControlKeyPressed(false);
            break;
        }
    }

    // lookup key binding
    if (_keyTranslator) {
        KeyboardTranslator::Entry entry = _keyTranslator->findEntry(event->key(), modifiers, states);
        // send result to terminal
        QByteArray textToSend;

        // special handling for the Alt (aka. Meta) modifier.  pressing
        // Alt+[Character] results in Esc+[Character] being sent
        // (unless there is an entry defined for this particular combination
        //  in the keyboard modifier)

        bool wantsAltModifier = entry.modifiers() & entry.modifierMask() & Qt::AltModifier;
        bool wantsMetaModifier = entry.modifiers() & entry.modifierMask() & Qt::MetaModifier;
        bool wantsAnyModifier = entry.state() & entry.stateMask() & KeyboardTranslator::AnyModifierState;

        if (modifiers & Qt::AltModifier && !(wantsAltModifier || wantsAnyModifier) && !event->text().isEmpty()) {
            textToSend.prepend("\033");
        }
        if (modifiers & Qt::MetaModifier && !(wantsMetaModifier || wantsAnyModifier) && !event->text().isEmpty()) {
            textToSend.prepend("\030@s");
        }

        uint8_t kittyFlags = 0;
        require(ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_KITTY_KEYBOARD_FLAGS, &kittyFlags));
        const auto encoded = !fromPaste && event->key() != 0 ? encodeKey(*event) : QByteArray();
        const bool negotiated = kittyFlags || (!fromPaste && event->key() != 0 && encoded != encodeKey(*event, true));
        if (!fromPaste && event->key() != 0 && negotiated
            && (entry.command() == KeyboardTranslator::NoCommand || (entry.command() & KeyboardTranslator::EraseCommand))) {
            if (!encoded.isEmpty())
                Q_EMIT outputFromKeypressEvent();
            Q_EMIT sendData(encoded.constData(), encoded.size());
            return;
        }
        if (entry.command() != KeyboardTranslator::NoCommand) {
            if (entry.command() & KeyboardTranslator::EraseCommand) {
                textToSend += eraseChar();
            } else {
                Q_EMIT handleCommandFromKeyboard(entry.command());
            }

            // TODO command handling
        } else if (!entry.text().isEmpty()) {
            textToSend += entry.text(true, modifiers);
        } else if (!fromPaste && event->key() != 0 && utf8()) {
            textToSend = encoded;
        } else if ((modifiers & KeyboardTranslator::CTRL_MOD) && event->key() >= 0x40 && event->key() < 0x5f) {
            textToSend += (event->key() & 0x1f);
        } else if (event->key() == Qt::Key_Tab) {
            textToSend += 0x09;
        } else if (event->key() == Qt::Key_PageUp) {
            textToSend += "\033[5~";
        } else if (event->key() == Qt::Key_PageDown) {
            textToSend += "\033[6~";
        } else {
            textToSend += _codec->fromUnicode(event->text());
        }

        if (!fromPaste && textToSend.length()) {
            Q_EMIT outputFromKeypressEvent();
        }
        Q_EMIT sendData(textToSend.constData(), textToSend.length());
    } else {
        // print an error message to the terminal if no key translator has been
        // set
        QString translatorError =
            tr("No keyboard translator available.  "
               "The information needed to convert key presses "
               "into characters to send to the terminal "
               "is missing.");
        reset();
        receiveData(translatorError.toUtf8().constData(), translatorError.size());
    }
}

char GhosttyEmulation::eraseChar() const
{
    if (!_keyTranslator)
        return '\b';
    KeyboardTranslator::Entry entry = _keyTranslator->findEntry(Qt::Key_Backspace, Qt::NoModifier, KeyboardTranslator::NoState);
    if (entry.text().size() > 0)
        return entry.text().at(0);
    else
        return '\b';
}


namespace
{
// SPDX-FileCopyrightText: 2026 Eike Hein <hein@kde.org>
// Logical key mapping adapted from KWI's ghostty-qt/QtInput.cpp.
struct KeyInput {
    GhosttyKey key{GHOSTTY_KEY_UNIDENTIFIED};
    GhosttyKeyAction action{GHOSTTY_KEY_ACTION_PRESS};
    GhosttyMods modifiers{0};
    GhosttyMods consumedModifiers{0};
    uint32_t codepoint{0};
    QByteArray text;
};
constexpr GhosttyKey logicalKey(int key, Qt::KeyboardModifiers mods)
{
    if (mods.testFlag(Qt::KeypadModifier)) {
        if (key >= Qt::Key_0 && key <= Qt::Key_9) {
            return GhosttyKey(GHOSTTY_KEY_NUMPAD_0 + key - Qt::Key_0);
        }

        switch (key) {
        case Qt::Key_Enter:
        case Qt::Key_Return:
            return GHOSTTY_KEY_NUMPAD_ENTER;
        case Qt::Key_Plus:
            return GHOSTTY_KEY_NUMPAD_ADD;
        case Qt::Key_Minus:
            return GHOSTTY_KEY_NUMPAD_SUBTRACT;
        case Qt::Key_Asterisk:
            return GHOSTTY_KEY_NUMPAD_MULTIPLY;
        case Qt::Key_Slash:
            return GHOSTTY_KEY_NUMPAD_DIVIDE;
        case Qt::Key_Period:
        case Qt::Key_Comma:
            return GHOSTTY_KEY_NUMPAD_DECIMAL;
        case Qt::Key_Equal:
            return GHOSTTY_KEY_NUMPAD_EQUAL;
        case Qt::Key_Home:
            return GHOSTTY_KEY_NUMPAD_HOME;
        case Qt::Key_End:
            return GHOSTTY_KEY_NUMPAD_END;
        case Qt::Key_Insert:
            return GHOSTTY_KEY_NUMPAD_INSERT;
        case Qt::Key_Delete:
            return GHOSTTY_KEY_NUMPAD_DELETE;
        case Qt::Key_PageUp:
            return GHOSTTY_KEY_NUMPAD_PAGE_UP;
        case Qt::Key_PageDown:
            return GHOSTTY_KEY_NUMPAD_PAGE_DOWN;
        case Qt::Key_Up:
            return GHOSTTY_KEY_NUMPAD_UP;
        case Qt::Key_Down:
            return GHOSTTY_KEY_NUMPAD_DOWN;
        case Qt::Key_Left:
            return GHOSTTY_KEY_NUMPAD_LEFT;
        case Qt::Key_Right:
            return GHOSTTY_KEY_NUMPAD_RIGHT;
        case Qt::Key_Clear:
            return GHOSTTY_KEY_NUMPAD_BEGIN;
        default:
            break;
        }
    }

    if (key >= Qt::Key_A && key <= Qt::Key_Z) {
        return GhosttyKey(GHOSTTY_KEY_A + key - Qt::Key_A);
    }

    if (key >= Qt::Key_0 && key <= Qt::Key_9) {
        return GhosttyKey(GHOSTTY_KEY_DIGIT_0 + key - Qt::Key_0);
    }

    if (key >= Qt::Key_F1 && key <= Qt::Key_F25) {
        return GhosttyKey(GHOSTTY_KEY_F1 + key - Qt::Key_F1);
    }

    switch (key) {
    case Qt::Key_Return:
    case Qt::Key_Enter:
        return GHOSTTY_KEY_ENTER;
    case Qt::Key_Escape:
        return GHOSTTY_KEY_ESCAPE;
    case Qt::Key_Tab:
    case Qt::Key_Backtab:
        return GHOSTTY_KEY_TAB;
    case Qt::Key_Backspace:
        return GHOSTTY_KEY_BACKSPACE;
    case Qt::Key_Insert:
        return GHOSTTY_KEY_INSERT;
    case Qt::Key_Delete:
        return GHOSTTY_KEY_DELETE;
    case Qt::Key_Home:
        return GHOSTTY_KEY_HOME;
    case Qt::Key_End:
        return GHOSTTY_KEY_END;
    case Qt::Key_PageUp:
        return GHOSTTY_KEY_PAGE_UP;
    case Qt::Key_PageDown:
        return GHOSTTY_KEY_PAGE_DOWN;
    case Qt::Key_Up:
        return GHOSTTY_KEY_ARROW_UP;
    case Qt::Key_Down:
        return GHOSTTY_KEY_ARROW_DOWN;
    case Qt::Key_Left:
        return GHOSTTY_KEY_ARROW_LEFT;
    case Qt::Key_Right:
        return GHOSTTY_KEY_ARROW_RIGHT;
    case Qt::Key_Space:
        return GHOSTTY_KEY_SPACE;
    case Qt::Key_Minus:
        return GHOSTTY_KEY_MINUS;
    case Qt::Key_Equal:
    case Qt::Key_Plus:
        return GHOSTTY_KEY_EQUAL;
    case Qt::Key_BracketLeft:
        return GHOSTTY_KEY_BRACKET_LEFT;
    case Qt::Key_BracketRight:
        return GHOSTTY_KEY_BRACKET_RIGHT;
    case Qt::Key_Backslash:
        return GHOSTTY_KEY_BACKSLASH;
    case Qt::Key_Semicolon:
        return GHOSTTY_KEY_SEMICOLON;
    case Qt::Key_Apostrophe:
        return GHOSTTY_KEY_QUOTE;
    case Qt::Key_QuoteLeft:
        return GHOSTTY_KEY_BACKQUOTE;
    case Qt::Key_Comma:
        return GHOSTTY_KEY_COMMA;
    case Qt::Key_Period:
        return GHOSTTY_KEY_PERIOD;
    case Qt::Key_Slash:
        return GHOSTTY_KEY_SLASH;
    case Qt::Key_Shift:
        return GHOSTTY_KEY_SHIFT_LEFT;
    case Qt::Key_Control:
        return GHOSTTY_KEY_CONTROL_LEFT;
    case Qt::Key_Alt:
        return GHOSTTY_KEY_ALT_LEFT;
    case Qt::Key_AltGr:
        return GHOSTTY_KEY_ALT_RIGHT;
    case Qt::Key_Meta:
        return GHOSTTY_KEY_META_LEFT;
    case Qt::Key_CapsLock:
        return GHOSTTY_KEY_CAPS_LOCK;
    case Qt::Key_NumLock:
        return GHOSTTY_KEY_NUM_LOCK;
    case Qt::Key_Menu:
        return GHOSTTY_KEY_CONTEXT_MENU;
    case Qt::Key_Print:
        return GHOSTTY_KEY_PRINT_SCREEN;
    case Qt::Key_ScrollLock:
        return GHOSTTY_KEY_SCROLL_LOCK;
    case Qt::Key_Pause:
        return GHOSTTY_KEY_PAUSE;
    default:
        return GHOSTTY_KEY_UNIDENTIFIED;
    }
}

GhosttyKey keyForEvent(const QKeyEvent &event)
{
    // TODO: Verify FreeBSD Wayland events and resolve FreeBSD X11 keys through XKB names.
    // Its X11 keycode tables can differ from Linux's evdev map.
#ifdef Q_OS_LINUX
    // Qt Wayland adds 8 to evdev keycodes; Qt XCB passes XKB keycodes through.
    // Linux's evdev XKB map uses the same offset. Keep synthetic events and
    // other platform plugins on the logical fallback.
    static const bool usesEvdev =
        QGuiApplication::platformName() == QLatin1String("xcb") || QGuiApplication::platformName().startsWith(QLatin1String("wayland"));

    if (!usesEvdev || event.nativeScanCode() < 8 || event.modifiers().testFlag(Qt::KeypadModifier)) {
        return logicalKey(event.key(), event.modifiers());
    }

    // Qt's special keys lie above the Unicode range. Preserve their layout
    // meaning, along with Space and unidentified keys, rather than treating them
    // as physical writing-system keys.
    if (event.key() <= Qt::Key_Space || event.key() > 0x10ffff) {
        // X11/XKB protocol keysyms carried by QKeyEvent::nativeVirtualKey().
        // We need these to distinguish modifier sides even when the keys are
        // remapped. Including these is a bit unorthodox, but it saves us a
        // dependency on libxkbcommon and they're virtually guaranteed to
        // never change.
        constexpr auto xkbShiftRight{0xffe2u};
        constexpr auto xkbControlRight{0xffe4u};
        constexpr auto xkbMetaRight{0xffe8u};
        constexpr auto xkbAltRight{0xffeau};
        constexpr auto xkbSuperRight{0xffecu};
        const auto key = logicalKey(event.key(), event.modifiers());

        switch (event.key()) {
        case Qt::Key_Shift:
            return event.nativeVirtualKey() == xkbShiftRight ? GHOSTTY_KEY_SHIFT_RIGHT : key;
        case Qt::Key_Control:
            return event.nativeVirtualKey() == xkbControlRight ? GHOSTTY_KEY_CONTROL_RIGHT : key;
        case Qt::Key_Alt:
            return event.nativeVirtualKey() == xkbAltRight ? GHOSTTY_KEY_ALT_RIGHT : key;
        case Qt::Key_Meta:
            return event.nativeVirtualKey() == xkbSuperRight || event.nativeVirtualKey() == xkbMetaRight ? GHOSTTY_KEY_META_RIGHT : key;
        default:
            return key;
        }
    }

    switch (event.nativeScanCode() - 8) {
    case KEY_A:
        return GHOSTTY_KEY_A;
    case KEY_B:
        return GHOSTTY_KEY_B;
    case KEY_C:
        return GHOSTTY_KEY_C;
    case KEY_D:
        return GHOSTTY_KEY_D;
    case KEY_E:
        return GHOSTTY_KEY_E;
    case KEY_F:
        return GHOSTTY_KEY_F;
    case KEY_G:
        return GHOSTTY_KEY_G;
    case KEY_H:
        return GHOSTTY_KEY_H;
    case KEY_I:
        return GHOSTTY_KEY_I;
    case KEY_J:
        return GHOSTTY_KEY_J;
    case KEY_K:
        return GHOSTTY_KEY_K;
    case KEY_L:
        return GHOSTTY_KEY_L;
    case KEY_M:
        return GHOSTTY_KEY_M;
    case KEY_N:
        return GHOSTTY_KEY_N;
    case KEY_O:
        return GHOSTTY_KEY_O;
    case KEY_P:
        return GHOSTTY_KEY_P;
    case KEY_Q:
        return GHOSTTY_KEY_Q;
    case KEY_R:
        return GHOSTTY_KEY_R;
    case KEY_S:
        return GHOSTTY_KEY_S;
    case KEY_T:
        return GHOSTTY_KEY_T;
    case KEY_U:
        return GHOSTTY_KEY_U;
    case KEY_V:
        return GHOSTTY_KEY_V;
    case KEY_W:
        return GHOSTTY_KEY_W;
    case KEY_X:
        return GHOSTTY_KEY_X;
    case KEY_Y:
        return GHOSTTY_KEY_Y;
    case KEY_Z:
        return GHOSTTY_KEY_Z;
    case KEY_0:
        return GHOSTTY_KEY_DIGIT_0;
    case KEY_1:
        return GHOSTTY_KEY_DIGIT_1;
    case KEY_2:
        return GHOSTTY_KEY_DIGIT_2;
    case KEY_3:
        return GHOSTTY_KEY_DIGIT_3;
    case KEY_4:
        return GHOSTTY_KEY_DIGIT_4;
    case KEY_5:
        return GHOSTTY_KEY_DIGIT_5;
    case KEY_6:
        return GHOSTTY_KEY_DIGIT_6;
    case KEY_7:
        return GHOSTTY_KEY_DIGIT_7;
    case KEY_8:
        return GHOSTTY_KEY_DIGIT_8;
    case KEY_9:
        return GHOSTTY_KEY_DIGIT_9;
    case KEY_MINUS:
        return GHOSTTY_KEY_MINUS;
    case KEY_EQUAL:
        return GHOSTTY_KEY_EQUAL;
    case KEY_LEFTBRACE:
        return GHOSTTY_KEY_BRACKET_LEFT;
    case KEY_RIGHTBRACE:
        return GHOSTTY_KEY_BRACKET_RIGHT;
    case KEY_BACKSLASH:
        return GHOSTTY_KEY_BACKSLASH;
    case KEY_SEMICOLON:
        return GHOSTTY_KEY_SEMICOLON;
    case KEY_APOSTROPHE:
        return GHOSTTY_KEY_QUOTE;
    case KEY_GRAVE:
        return GHOSTTY_KEY_BACKQUOTE;
    case KEY_COMMA:
        return GHOSTTY_KEY_COMMA;
    case KEY_DOT:
        return GHOSTTY_KEY_PERIOD;
    case KEY_SLASH:
        return GHOSTTY_KEY_SLASH;
    case KEY_102ND:
        return GHOSTTY_KEY_INTL_BACKSLASH;
    case KEY_RO:
        return GHOSTTY_KEY_INTL_RO;
    case KEY_YEN:
        return GHOSTTY_KEY_INTL_YEN;
    default:
        return logicalKey(event.key(), event.modifiers());
    }
#else
    return logicalKey(event.key(), event.modifiers());
#endif
}
GhosttyMods ghosttyModifiers(Qt::KeyboardModifiers mods)
{
    return (mods.testFlag(Qt::ShiftModifier) ? GHOSTTY_MODS_SHIFT : 0) | (mods.testFlag(Qt::ControlModifier) ? GHOSTTY_MODS_CTRL : 0)
        | (mods.testFlag(Qt::AltModifier) ? GHOSTTY_MODS_ALT : 0) | (mods.testFlag(Qt::MetaModifier) ? GHOSTTY_MODS_SUPER : 0);
}

KeyInput keyInput(const QKeyEvent &event)
{
    KeyInput result;
    result.key = keyForEvent(event);
    result.action = event.type() == QEvent::KeyRelease ? GHOSTTY_KEY_ACTION_RELEASE
        : event.isAutoRepeat()                         ? GHOSTTY_KEY_ACTION_REPEAT
                                                       : GHOSTTY_KEY_ACTION_PRESS;
    auto modifiers = event.modifiers();

    if (event.key() == Qt::Key_Backtab)
        modifiers |= Qt::ShiftModifier;

    // Qt already applies the keyboard layout and AltGr to the event text.
    if (modifiers.testFlag(Qt::GroupSwitchModifier))
        modifiers &= ~(Qt::ControlModifier | Qt::AltModifier);

    result.modifiers = ghosttyModifiers(modifiers);
    result.text = event.text().toUtf8();

    if (event.key() >= 0x20 && event.key() <= 0x10ffff)
        result.codepoint = QChar::toLower(char32_t(event.key()));
    else if (!event.text().isEmpty())
        result.codepoint = event.text().toUcs4().first();
    const bool printable{!event.text().isEmpty() && event.text().front().isPrint()};

    if (printable && !modifiers.testFlag(Qt::ControlModifier))
        result.consumedModifiers = ghosttyModifiers(modifiers & Qt::ShiftModifier);

    // Ghostty needs printable key text rather than Qt's C0 text for Ctrl+letter.
    if (modifiers.testFlag(Qt::ControlModifier) && result.text.size() == 1 && quint8(result.text.at(0)) < 0x20 && result.codepoint >= 0x20
        && result.codepoint <= 0x10ffff) {
        char32_t printableCodepoint{result.codepoint};

        if (modifiers.testFlag(Qt::ShiftModifier) && printableCodepoint >= U'a' && printableCodepoint <= U'z')
            printableCodepoint -= U'a' - U'A';

        result.text = QString::fromUcs4(&printableCodepoint, 1).toUtf8();
    }

    return result;
}
}

QByteArray GhosttyEmulation::encodeKey(const QKeyEvent &event, bool legacyProtocol)
{
    require(ghostty_key_encoder_set_from_terminal(_keyEncoder, _terminal));
    if (legacyProtocol) {
        const bool disabled = false;
        const GhosttyKittyKeyFlags flags = 0;
        require(ghostty_key_encoder_set(_keyEncoder, GHOSTTY_KEY_ENCODER_OPT_MODIFY_OTHER_KEYS_STATE_2, &disabled));
        require(ghostty_key_encoder_set(_keyEncoder, GHOSTTY_KEY_ENCODER_OPT_KITTY_FLAGS, &flags));
    }
    const auto input = keyInput(event);
    require(ghostty_key_event_set_key(_keyEvent, input.key));
    require(ghostty_key_event_set_action(_keyEvent, input.action));
    require(ghostty_key_event_set_mods(_keyEvent, input.modifiers));
    require(ghostty_key_event_set_consumed_mods(_keyEvent, input.consumedModifiers));
    require(ghostty_key_event_set_utf8(_keyEvent, {reinterpret_cast<const uint8_t *>(input.text.constData()), size_t(input.text.size())}));
    require(ghostty_key_event_set_unshifted_codepoint(_keyEvent, input.codepoint));
    size_t size = 0;
    auto result = ghostty_key_encoder_encode(_keyEncoder, _keyEvent, nullptr, 0, &size);
    if (result != GHOSTTY_OUT_OF_SPACE)
        require(result);
    QByteArray encoded(size, Qt::Uninitialized);
    if (size)
        require(ghostty_key_encoder_encode(_keyEncoder, _keyEvent, reinterpret_cast<uint8_t *>(encoded.data()), size, &size));
    encoded.resize(size);
    return encoded;
}
