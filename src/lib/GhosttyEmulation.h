// SPDX-FileCopyrightText: 2026 Uri Herrera <uri_herrera@nxos.org>
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Emulation.h"
#include "Character.h"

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

Q_SIGNALS:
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
