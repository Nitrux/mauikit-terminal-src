// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QHashFunctions>
#include <QImage>
#include <QMetaType>
#include <QPoint>
#include <QRect>
#include <QVector>

namespace Konsole
{
// Storage IDs for anonymous placements occupy a separate namespace from p=.
struct ImagePlacementKey
{
    quint32 image = 0;
    quint32 placement = 0;
    bool anonymous = false;
    explicit operator bool() const { return image != 0; }
    bool operator==(const ImagePlacementKey &other) const = default;
};
inline size_t qHash(const ImagePlacementKey &key, size_t seed = 0)
{
    return qHashMulti(seed, key.image, key.placement, key.anonymous);
}

// Immutable pixel snapshots cross the GUI/render-thread boundary with the cells.
struct TerminalImage
{
    enum Layer { BelowBackground, BelowText, AboveText };
    quint32 id = 0;
    quint32 placement = 0;
    quint32 number = 0;
    quint32 storagePlacement = 0;
    bool storagePlacementAnonymous = false;
    bool placementResolved = false;
    ImagePlacementKey parent;
    int kind = 0;
    quint64 revision = 0;
    bool detached = false;
    Layer layer = AboveText;
    int z = 0;
    int column = 0;
    qint64 line = 0;
    qint64 archiveEnd = -1;
    QPoint offset;
    QSize size;
    QSize cellSize;
    QRect source;
    QImage pixels;
};
}
Q_DECLARE_METATYPE(QVector<Konsole::TerminalImage>)
