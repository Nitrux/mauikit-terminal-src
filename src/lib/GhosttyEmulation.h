// SPDX-FileCopyrightText: 2026 Uri Herrera <uri_herrera@nxos.org>
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Emulation.h"
#include "Character.h"
#include "TerminalImage.h"
#include <QElapsedTimer>
#include <QSet>

#include <ghostty/vt.h>

namespace Konsole
{
/** libghostty-vt parser with MauiKit's existing display and history storage. */
class GhosttyEmulation final : public Emulation
{
    Q_OBJECT

public:
    GhosttyEmulation();
    ~GhosttyEmulation() override;
    void receiveData(const char *text, int length) override;
    void setImageSize(int lines, int columns) override;
    void clearHistory() override;
    void clearEntireScreen() override;
    void reset() override;
    char eraseChar() const override;
    void sendString(const char *text, int length = -1) override;
    void sendText(const QString &text) override;
    void sendKeyEvent(QKeyEvent *event, bool fromPaste) override;
    void sendMouseEvent(int buttons, int column, int line, int eventType) override;
    void setColors(std::span<const ColorEntry> colors);
    void focusLost();
    void focusGained();
    void setCellSize(const QSize &size);
    const QVector<TerminalImage> &inlineImages() const { return _inlineImages; }
    qint64 imageHistoryLines() const { return _archivedLines; }

Q_SIGNALS:
    void imagesChanged(const QVector<Konsole::TerminalImage> &images, qint64 historyLines);
    void colorsChanged(const QColor &foreground, const QColor &background, const QList<QColor> &palette);

protected:
    void setMode(int mode) override;
    void resetMode(int mode) override;

private:
    bool modeEnabled(GhosttyMode mode) const;
    bool alternateScreen() const;
    void writeUtf8(const QByteArray &bytes);
    void archiveHistory();
    void updateImage();
    QVector<Character> historyRow(uint32_t row, LineProperty &properties) const;
    QByteArray encodeKey(const QKeyEvent &event, bool legacyProtocol = false);
    void flushHeldHistory();
    void endRenderHold();
    void observeSequence();
    void discardGhosttyHistory();
    void initializeImages();
    void updateInlineImages();
    void tickInlineImages();
    void observeImageByte(char byte);
    void applyArchivedImageCommand();
    bool observeImageResponse(const QByteArray &response);
    void discardImageHistoryPlacements();
    void beginImageCommand();
    bool validateImageHeader();
    bool beginImagePayloadValidation();
    void validateImagePayloadByte(char byte);
    bool finishImagePayload();
    void removeArchivedImagePlacements(QSet<ImagePlacementKey> removed);
    QHash<ImagePlacementKey, ImagePlacementKey> _imageParents[2];
    QSet<ImagePlacementKey> _liveImagePlacements[2];
    struct ImagePlacementInfo {
        TerminalImage image;
        QPoint parentOffset;
    };
    QHash<ImagePlacementKey, ImagePlacementInfo> _imagePlacementInfo[2];
    QByteArray _imageChunkHeader[2];
    int _imageChunkQuiet[2] = {0, 0};
    QPoint _imageCursorBefore;
    quint32 _imageResponseId = 0;
    int _imageReplyQuiet = 0;
    bool _imageReplyActive = false;
    bool _imageFilterReply = false;
    bool _imageReplyFailed = false;
    bool _imageReplyReceived = false;
    QHash<quint64, int> _imagePlacementCountsBefore;
    GhosttyTerminal _imageVerifier = nullptr;
    quint64 _imageStorageBefore = 0;
    quint64 _imageGenerationBefore = 0;
    bool _imageCommandBegun = false;
    bool _imagePayloadSeen = false;
    bool _imageValidatePayload = false;
    bool _imageValidateInitiation = false;
    bool _imagePayloadAccepted = true;
    bool _completedImageAccepted = true;
    QHash<quint32, QList<quint32>> _numberedImageIds[2];
    QByteArray _imageHeader;
    QByteArray _completedImageHeader;
    int _imageCommandState = 0;
    bool _imageHeaderOverflow = false;
    QVector<TerminalImage> _inlineImages;
    QVector<TerminalImage> _screenImages[2];
    qint64 _archivedLines = 0;
    QSize _cellSize{0, 0};
    QTimer _imageTimer;
    QElapsedTimer _imageClock;
    GhosttyRenderStateImageIterator _imageIterator = nullptr;
    GhosttyKittyGraphicsPlacementIterator _storagePlacements = nullptr;

    GhosttyTerminal _terminal = nullptr;
    GhosttyRenderState _renderState = nullptr;
    GhosttyRenderStateRowIterator _rows = nullptr;
    GhosttyRenderStateRowCells _cells = nullptr;
    GhosttyKeyEncoder _keyEncoder = nullptr;
    GhosttyKeyEvent _keyEvent = nullptr;
    QByteArray _sequence;
    struct HistoryRow {
        QVector<Character> cells;
        LineProperty properties;
    };
    std::vector<HistoryRow> _heldHistory;
    QTimer _holdTimer;
    bool _renderHeld = false;
    QColor _foreground;
    QColor _background;
    QList<QColor> _palette;
    bool _atGround = true;
    bool _clearRequested = false;
    KeyboardCursorShape _cursorShape = KeyboardCursorShape::BlockCursor;
    bool _cursorBlinking = false;
};
}
