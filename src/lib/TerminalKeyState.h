// SPDX-FileCopyrightText: 2026 Uri Herrera <uri_herrera@nxos.org>
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QKeyEvent>
#include <QSet>

namespace Konsole
{
/** Tracks presses forwarded to the process, excluding locally handled keys. */
class TerminalKeyState
{
public:
    void press(const QKeyEvent *event) { _pressed.insert(identity(event)); }
    bool release(const QKeyEvent *event)
    {
        return !event->isAutoRepeat() && _pressed.remove(identity(event));
    }
    void clear() { _pressed.clear(); }

private:
    static quint64 identity(const QKeyEvent *event)
    {
        return event->nativeScanCode() ? (quint64(1) << 32) | event->nativeScanCode() : quint64(event->key());
    }
    QSet<quint64> _pressed;
};
}
