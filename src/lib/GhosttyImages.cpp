// SPDX-License-Identifier: GPL-2.0-or-later
#include "GhosttyEmulation.h"
#include "Screen.h"

#include <QBuffer>
#include <QImageReader>
#include <QSet>
#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <tuple>
#include <utility>

using namespace Konsole;

namespace
{
constexpr quint64 PixelBudget = 64 * 1024 * 1024;

bool readPng(void *, const GhosttyAllocator *allocator, const uint8_t *bytes, size_t length, GhosttySysImage *result)
{
    if (!result || length > PixelBudget)
        return false;
    QByteArray encoded = QByteArray::fromRawData(reinterpret_cast<const char *>(bytes), qsizetype(length));
    QBuffer device(&encoded);
    if (!device.open(QIODevice::ReadOnly))
        return false;
    QImageReader decoder(&device, "png");
    const QSize dimensions = decoder.size();
    if (dimensions.isEmpty() || quint64(dimensions.width()) * dimensions.height() > PixelBudget / 4)
        return false;
    const QImage decoded = decoder.read().convertToFormat(QImage::Format_RGBA8888);
    if (decoded.isNull() || decoded.size() != dimensions)
        return false;
    const size_t stride = size_t(dimensions.width()) * 4;
    const size_t allocation = stride * dimensions.height();
    auto *destination = ghostty_alloc(allocator, allocation);
    if (!destination)
        return false;
    for (int row = 0; row < dimensions.height(); ++row)
        std::memcpy(destination + row * stride, decoded.constScanLine(row), stride);
    result->width = dimensions.width();
    result->height = dimensions.height();
    result->data = destination;
    result->data_len = allocation;
    return true;
}

QHash<char, QByteArray> imageFields(const QByteArray &header)
{
    QHash<char, QByteArray> fields;
    for (const auto &field : header.split(',')) {
        if (field.size() < 3 || field[1] != '=')
            return {};
        fields.insert(field[0], field.sliced(2));
    }
    return fields;
}

// Ghostty parses a one-character non-digit control value as its ASCII value.
// Header validity is checked by Ghostty before these flags are interpreted.
quint32 imageControlValue(const QByteArray &value)
{
    if (value.size() == 1 && (value[0] < '0' || value[0] > '9'))
        return quint8(value[0]);
    return value.toUInt();
}

ImagePlacementKey placementKey(const TerminalImage &image)
{
    if (!image.placementResolved)
        return {};
    return {image.id, image.storagePlacement, image.storagePlacementAnonymous};
}

struct StoredPlacement
{
    TerminalImage image;
    bool visible = false;
    QHash<char, quint32> parameters;
    bool virtualPlacement = false;
};

QVector<StoredPlacement> storedPlacements(GhosttyKittyGraphics storage, GhosttyTerminal terminal,
                                         GhosttyKittyGraphicsPlacementIterator &iterator, qint64 origin, const QSize &cellSize)
{
    QVector<StoredPlacement> result;
    if (!storage || ghostty_kitty_graphics_get(storage, GHOSTTY_KITTY_GRAPHICS_DATA_PLACEMENT_ITERATOR, &iterator) != GHOSTTY_SUCCESS)
        return result;
    while (ghostty_kitty_graphics_placement_next(iterator)) {
        StoredPlacement entry;
        auto &image = entry.image;
        ghostty_kitty_graphics_placement_get(iterator, GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_IMAGE_ID, &image.id);
        ghostty_kitty_graphics_placement_get(iterator, GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_PLACEMENT_ID, &image.storagePlacement);
        const QPair<char, GhosttyKittyGraphicsPlacementData> fields[] = {
            {'x', GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_SOURCE_X}, {'y', GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_SOURCE_Y},
            {'w', GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_SOURCE_WIDTH}, {'h', GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_SOURCE_HEIGHT},
            {'c', GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_COLUMNS}, {'r', GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_ROWS}
        };
        for (const auto &field : fields) {
            uint32_t value = 0;
            ghostty_kitty_graphics_placement_get(iterator, field.second, &value);
            entry.parameters.insert(field.first, value);
        }
        ghostty_kitty_graphics_placement_get(iterator, GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_IS_VIRTUAL, &entry.virtualPlacement);
        uint32_t x = 0, y = 0;
        ghostty_kitty_graphics_placement_get(iterator, GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_X_OFFSET, &x);
        ghostty_kitty_graphics_placement_get(iterator, GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_Y_OFFSET, &y);
        ghostty_kitty_graphics_placement_get(iterator, GHOSTTY_KITTY_GRAPHICS_PLACEMENT_DATA_Z, &image.z);
        image.offset = QPoint(cellSize.width() > 0 ? std::min(x, uint32_t(cellSize.width() - 1)) : 0,
                              cellSize.height() > 0 ? std::min(y, uint32_t(cellSize.height() - 1)) : 0);
        GhosttyKittyGraphicsPlacementRenderInfo info{};
        info.size = sizeof(info);
        if (ghostty_kitty_graphics_placement_render_info(iterator, ghostty_kitty_graphics_image(storage, image.id), terminal, &info) == GHOSTTY_SUCCESS) {
            entry.visible = info.viewport_visible;
            image.column = info.viewport_col;
            image.line = origin + info.viewport_row;
            image.size = QSize(info.pixel_width, info.pixel_height);
            image.source = QRect(info.source_x, info.source_y, info.source_width, info.source_height);
        }
        result.append(entry);
    }
    return result;
}

bool samePlacementGeometry(const TerminalImage &a, const TerminalImage &b)
{
    return a.id == b.id && a.column == b.column && a.line == b.line && a.offset == b.offset
        && a.size == b.size && a.source == b.source && a.z == b.z;
}

QHash<quint64, int> placementCounts(const QVector<StoredPlacement> &placements)
{
    QHash<quint64, int> result;
    for (const auto &entry : placements)
        ++result[(quint64(entry.image.id) << 32) | entry.image.storagePlacement];
    return result;
}

QSet<ImagePlacementKey> survivingPlacements(const QSet<ImagePlacementKey> &known, const QHash<quint64, int> &counts)
{
    QSet<ImagePlacementKey> result;
    for (const auto &key : known) {
        // The raw integer alone cannot distinguish the two namespaces. Keep
        // both known tags while storage contains them; protocol deletion and
        // history retirement remove the precise keys separately.
        if (counts.contains((quint64(key.image) << 32) | key.placement))
            result.insert(key);
    }
    return result;
}

QImage pixelsFor(GhosttyKittyGraphics storage, quint32 id)
{
    const auto handle = ghostty_kitty_graphics_image(storage, id);
    if (!handle)
        return {};
    uint32_t width = 0, height = 0;
    GhosttyKittyImageFormat format{};
    GhosttyString bytes{};
    if (ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_WIDTH, &width) != GHOSTTY_SUCCESS
        || ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_HEIGHT, &height) != GHOSTTY_SUCCESS
        || ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_FORMAT, &format) != GHOSTTY_SUCCESS
        || ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_PIXELS, &bytes) != GHOSTTY_SUCCESS
        || !width || !height || quint64(width) * height > PixelBudget / 4)
        return {};
    int channels = 0;
    switch (format) {
    case GHOSTTY_KITTY_IMAGE_FORMAT_RGBA: channels = 4; break;
    case GHOSTTY_KITTY_IMAGE_FORMAT_RGB: channels = 3; break;
    case GHOSTTY_KITTY_IMAGE_FORMAT_GRAY_ALPHA: channels = 2; break;
    case GHOSTTY_KITTY_IMAGE_FORMAT_GRAY: channels = 1; break;
    default: return {};
    }
    if (!bytes.ptr || bytes.len != quint64(width) * height * channels)
        return {};
    QImage image(int(width), int(height), QImage::Format_RGBA8888);
    if (image.isNull())
        return {};
    for (uint32_t y = 0; y < height; ++y) {
        auto *output = image.scanLine(y);
        const auto *input = bytes.ptr + size_t(y) * width * channels;
        for (uint32_t x = 0; x < width; ++x) {
            const bool gray = channels <= 2;
            output[0] = input[0];
            output[1] = gray ? input[0] : input[1];
            output[2] = gray ? input[0] : input[2];
            output[3] = channels == 4 ? input[3] : channels == 2 ? input[1] : 255;
            input += channels;
            output += 4;
        }
    }
    return image;
}
}

void GhosttyEmulation::initializeImages()
{
    static std::once_flag decoder;
    std::call_once(decoder, [] {
        if (ghostty_sys_set(GHOSTTY_SYS_OPT_DECODE_PNG, reinterpret_cast<const void *>(readPng)) != GHOSTTY_SUCCESS)
            qFatal("Unable to install terminal PNG decoder");
    });
}

void GhosttyEmulation::setCellSize(const QSize &size)
{
    if (size.isEmpty() || size == _cellSize)
        return;
    _cellSize = size;
    const auto grid = imageSize();
    if (ghostty_terminal_resize(_terminal, grid.width(), grid.height(), size.width(), size.height()) != GHOSTTY_SUCCESS)
        qFatal("Unable to set terminal cell size");
    updateImage();
    bufferedUpdate();
}

void GhosttyEmulation::tickInlineImages()
{
    GhosttyKittyGraphics storage = nullptr;
    if (ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &storage) != GHOSTTY_SUCCESS || !storage)
        return;
    uint64_t deadline = 0;
    const uint64_t now = _imageClock.elapsed();
    if (ghostty_kitty_graphics_animation_tick(storage, now, &deadline) == GHOSTTY_SUCCESS)
        _imageTimer.start(int(std::min<uint64_t>(std::max<uint64_t>(1, deadline > now ? deadline - now : 1), std::numeric_limits<int>::max())));
    else
        _imageTimer.stop();
}

void GhosttyEmulation::updateInlineImages()
{
    if (!_imageIterator)
        return;
    const bool alternate = alternateScreen();
    const qint64 origin = alternate ? 0 : _archivedLines;
    auto &previous = _screenImages[alternate ? 1 : 0];
    GhosttyKittyGraphics storage = nullptr;
    ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &storage);
    auto stored = storedPlacements(storage, _terminal, _storagePlacements, origin, _cellSize);
    const int screen = alternate ? 1 : 0;
    auto &metadata = _imagePlacementInfo[screen];
    const auto placements = survivingPlacements(_liveImagePlacements[screen], placementCounts(stored));
    _liveImagePlacements[screen] = placements;
    for (auto i = metadata.begin(); i != metadata.end();) {
        if (!placements.contains(i.key()))
            i = metadata.erase(i);
        else
            ++i;
    }
    // Share one allocation per image generation across archived and new
    // placements, including placements first received in the same PTY read.
    QHash<quint32, QPair<quint64, QImage>> cache;
    const auto refresh = [&](TerminalImage &image) {
        if (!storage)
            return false;
        const auto handle = ghostty_kitty_graphics_image(storage, image.id);
        uint64_t revision = 0;
        if (!handle)
            return image.detached && !image.pixels.isNull();
        if (ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_GENERATION, &revision) != GHOSTTY_SUCCESS)
            return false;
        auto found = cache.constFind(image.id);
        if (found == cache.cend()) {
            const auto old = std::find_if(previous.cbegin(), previous.cend(), [&](const auto &entry) {
                return entry.id == image.id && entry.revision == revision;
            });
            QImage pixels = old == previous.cend() ? pixelsFor(storage, image.id) : old->pixels;
            if (pixels.isNull())
                return false;
            cache.insert(image.id, {revision, pixels});
            found = cache.constFind(image.id);
        }
        image.detached = false;
        image.revision = found->first;
        image.pixels = found->second;
        ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_NUMBER, &image.number);
        return true;
    };
    QVector<TerminalImage> live;
    if (storage && ghostty_render_state_get(_renderState, GHOSTTY_RENDER_STATE_DATA_IMAGE_ITERATOR, &_imageIterator) == GHOSTTY_SUCCESS) {
        while (ghostty_render_state_image_iterator_next(_imageIterator)) {
            TerminalImage image;
            GhosttyImageProtocol protocol{};
            GhosttyImageLayer layer{};
            GhosttyRenderStateKittyPlacementKind kind{};
            int32_t column = 0, row = 0, z = 0;
            uint32_t ox = 0, oy = 0, w = 0, h = 0, sx = 0, sy = 0, sw = 0, sh = 0;
            const GhosttyRenderStateImageData fields[] = {
                GHOSTTY_RENDER_STATE_IMAGE_DATA_PROTOCOL, GHOSTTY_RENDER_STATE_IMAGE_DATA_IMAGE_ID,
                GHOSTTY_RENDER_STATE_IMAGE_DATA_KITTY_KIND,
                GHOSTTY_RENDER_STATE_IMAGE_DATA_KITTY_PLACEMENT_ID, GHOSTTY_RENDER_STATE_IMAGE_DATA_IMAGE_GENERATION,
                GHOSTTY_RENDER_STATE_IMAGE_DATA_LAYER, GHOSTTY_RENDER_STATE_IMAGE_DATA_Z,
                GHOSTTY_RENDER_STATE_IMAGE_DATA_VIEWPORT_COL, GHOSTTY_RENDER_STATE_IMAGE_DATA_VIEWPORT_ROW,
                GHOSTTY_RENDER_STATE_IMAGE_DATA_CELL_OFFSET_X, GHOSTTY_RENDER_STATE_IMAGE_DATA_CELL_OFFSET_Y,
                GHOSTTY_RENDER_STATE_IMAGE_DATA_PIXEL_WIDTH, GHOSTTY_RENDER_STATE_IMAGE_DATA_PIXEL_HEIGHT,
                GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_X, GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_Y,
                GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_WIDTH, GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_HEIGHT
            };
            void *values[] = {&protocol, &image.id, &kind, &image.placement, &image.revision, &layer, &z, &column, &row,
                              &ox, &oy, &w, &h, &sx, &sy, &sw, &sh};
            if (ghostty_render_state_image_get_multi(_imageIterator, std::size(fields), fields, values, nullptr) != GHOSTTY_SUCCESS
                || protocol != GHOSTTY_IMAGE_PROTOCOL_KITTY || !w || !h || _cellSize.isEmpty())
                continue;
            image.layer = layer == GHOSTTY_IMAGE_LAYER_BELOW_BACKGROUND ? TerminalImage::BelowBackground
                : layer == GHOSTTY_IMAGE_LAYER_BELOW_TEXT ? TerminalImage::BelowText : TerminalImage::AboveText;
            image.kind = kind;
            image.z = z;
            image.column = column;
            image.line = origin + row;
            image.offset = QPoint(ox, oy);
            image.size = QSize(w, h);
            image.cellSize = _cellSize;
            image.source = QRect(sx, sy, sw, sh);
            if (!refresh(image))
                continue;
            live.append(std::move(image));
        }
    }
    // Public p= identifies explicit placements directly. Anonymous IDs are
    // resolved from accepted placement records, including chains whose root
    // is virtual and therefore has no storage-side viewport position.
    const auto virtualTarget = [&](quint32 id, quint32 requested) {
        ImagePlacementKey best;
        for (const auto &key : placements) {
            const auto record = metadata.constFind(key);
            if (key.image != id || record == metadata.cend()
                || record->image.kind != GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_VIRTUAL
                || (requested && (key.anonymous || key.placement != requested)))
                continue;
            if (!best || (best.anonymous && !key.anonymous)
                || (best.anonymous == key.anonymous && key.placement < best.placement))
                best = key;
        }
        return best;
    };
    QSet<ImagePlacementKey> rendered;
    for (auto &image : live) {
        if (image.kind != GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_VIRTUAL)
            continue;
        const auto target = virtualTarget(image.id, image.placement);
        if (!target)
            continue;
        image.storagePlacement = target.placement;
        image.storagePlacementAnonymous = target.anonymous;
        image.placementResolved = true;
        // A virtual placement can produce many cropped placeholder runs.
        // Keep the full placement record separate from those render entries.
        rendered.insert(target);
    }
    for (bool anonymous : {false, true}) {
        for (auto &image : live) {
            if (image.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_VIRTUAL
                || (!image.placement) != anonymous)
                continue;
            if (image.placement) {
                image.storagePlacement = image.placement;
                image.storagePlacementAnonymous = false;
                image.placementResolved = true;
            } else {
                for (const auto &key : placements) {
                    if (!key.anonymous || key.image != image.id || rendered.contains(key))
                        continue;
                    const auto record = metadata.constFind(key);
                    if (record == metadata.cend())
                        continue;
                    auto expected = record->image;
                    if (expected.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_RELATIVE) {
                        ImagePlacementKey root = key;
                        QPoint offset;
                        QSet<ImagePlacementKey> visited;
                        while (_imageParents[screen].contains(root) && !visited.contains(root)) {
                            visited.insert(root);
                            offset += metadata.value(root).parentOffset;
                            root = _imageParents[screen].value(root);
                        }
                        const auto anchor = metadata.constFind(root);
                        if (anchor == metadata.cend())
                            continue;
                        expected.column = anchor->image.column + offset.x();
                        expected.line = anchor->image.line + offset.y();
                        if (anchor->image.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_VIRTUAL) {
                            bool found = false;
                            for (const auto &placeholder : live) {
                                if (placeholder.kind != GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_VIRTUAL
                                    || placementKey(placeholder) != root)
                                    continue;
                                if (!found) {
                                    expected.column = placeholder.column + offset.x();
                                    expected.line = placeholder.line + offset.y();
                                    found = true;
                                } else {
                                    expected.column = std::min(expected.column, placeholder.column + offset.x());
                                    expected.line = std::min(expected.line, placeholder.line + offset.y());
                                }
                            }
                            if (!found)
                                continue;
                        }
                    }
                    const bool geometry = samePlacementGeometry(expected, image);
                    const bool storedGeometry = std::any_of(stored.cbegin(), stored.cend(), [&](const auto &entry) {
                        return entry.visible && entry.image.id == key.image && entry.image.storagePlacement == key.placement
                            && samePlacementGeometry(entry.image, image);
                    });
                    if (!geometry && !storedGeometry)
                        continue;
                    image.storagePlacement = key.placement;
                    image.storagePlacementAnonymous = key.anonymous;
                    image.placementResolved = true;
                    break;
                }
            }
            const auto key = placementKey(image);
            if (key) {
                rendered.insert(key);
                image.parent = _imageParents[screen].value(key);
                if (metadata.contains(key)) {
                    metadata[key].image = image;
                    metadata[key].image.pixels = {};
                }
            }
        }
    }
    QVector<TerminalImage> next;
    const qint64 oldest = origin - _primaryScreen->getHistLines() - _heldHistory.size();
    const auto archivedParent = [&](const TerminalImage &image) {
        ImagePlacementKey parent = _imageParents[alternate ? 1 : 0].value(placementKey(image), image.parent);
        QSet<ImagePlacementKey> visited;
        while (parent && !visited.contains(parent)) {
            visited.insert(parent);
            const ImagePlacementKey ancestor = _imageParents[alternate ? 1 : 0].value(parent);
            if (ancestor) {
                parent = ancestor;
                continue;
            }
            const auto root = std::find_if(previous.cbegin(), previous.cend(), [&](const auto &entry) {
                return placementKey(entry) == parent;
            });
            if (root == previous.cend())
                return false;
            auto retained = *root;
            const qint64 bottom = retained.line + (retained.offset.y() + retained.size.height() + retained.cellSize.height() - 1) / retained.cellSize.height();
            return retained.line < origin && bottom > oldest && refresh(retained);
        }
        return false;
    };
    if (!alternate) {
        for (auto image : previous) {
            if (!image.placementResolved)
                continue;
            const qint64 bottom = image.line + (image.offset.y() + image.size.height() + image.cellSize.height() - 1) / image.cellSize.height();
            const bool relative = image.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_RELATIVE;
            const bool inherited = relative && archivedParent(image);
            // Trimming Ghostty's text rows also removes relative placements.
            // The external archive owns their anchors and dependencies together.
            const bool exists = image.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_FIXED || inherited
                || placements.contains(placementKey(image));
            if ((image.line < origin || inherited) && bottom > oldest && exists && refresh(image))
                next.append(std::move(image));
        }
    }
    for (auto &image : live) {
        // Replace the archived half of this very placement. Anonymous siblings
        // are distinct even when they share pixels and occupy the same cells.
        next.erase(std::remove_if(next.begin(), next.end(), [&](const auto &entry) {
            return placementKey(entry) == placementKey(image)
                && (image.kind != GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_VIRTUAL
                    || (entry.line == image.line && entry.column == image.column));
        }), next.end());
    }
    next += live;
    std::stable_sort(next.begin(), next.end(), [](const auto &a, const auto &b) {
        return std::tie(a.layer, a.z, a.id, a.placement) < std::tie(b.layer, b.z, b.id, b.placement);
    });
    // Bound retained pixel snapshots independently of text history. QImage shares
    // pixels for repeated placements, so charge each allocation only once.
    QSet<qint64> allocations;
    quint64 bytes = 0;
    for (auto i = next.end(); i != next.begin();) {
        --i;
        const qint64 key = i->pixels.cacheKey();
        if (!allocations.contains(key)) {
            if (bytes + quint64(i->pixels.sizeInBytes()) > PixelBudget) {
                i = next.erase(i);
                continue;
            }
            allocations.insert(key);
            bytes += i->pixels.sizeInBytes();
        }
    }
    QSet<ImagePlacementKey> retainedKeys;
    for (const auto &image : next)
        retainedKeys.insert(placementKey(image));
    next.erase(std::remove_if(next.begin(), next.end(), [&](const auto &image) {
        const ImagePlacementKey key = placementKey(image);
        if (!image.placementResolved || rendered.contains(key)
            || image.kind != GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_RELATIVE || placements.contains(key))
            return false;
        ImagePlacementKey parent = _imageParents[alternate ? 1 : 0].value(key, image.parent);
        QSet<ImagePlacementKey> visited;
        while (parent && !visited.contains(parent)) {
            visited.insert(parent);
            const ImagePlacementKey ancestor = _imageParents[alternate ? 1 : 0].value(parent);
            if (!ancestor)
                return !retainedKeys.contains(parent);
            parent = ancestor;
        }
        return true;
    }), next.end());
    previous = next;
    auto &parents = _imageParents[alternate ? 1 : 0];
    QSet<ImagePlacementKey> tracked = placements;
    for (const auto &image : next)
        tracked.insert(placementKey(image));
    bool expanded;
    do {
        expanded = false;
        for (auto i = parents.cbegin(); i != parents.cend(); ++i) {
            if (tracked.contains(i.key()) && !tracked.contains(i.value())) {
                tracked.insert(i.value());
                expanded = true;
            }
        }
    } while (expanded);
    for (auto i = parents.begin(); i != parents.end();) {
        if (!tracked.contains(i.key()))
            i = parents.erase(i);
        else
            ++i;
    }
    auto &numbers = _numberedImageIds[alternate ? 1 : 0];
    for (auto i = numbers.begin(); i != numbers.end();) {
        auto &ids = i.value();
        ids.erase(std::remove_if(ids.begin(), ids.end(), [&](quint32 id) {
            const bool retained = std::any_of(next.cbegin(), next.cend(), [&](const auto &image) {
                return id ? image.id == id : image.number == i.key();
            });
            return !retained && (!id || !storage || !ghostty_kitty_graphics_image(storage, id));
        }), ids.end());
        if (ids.isEmpty())
            i = numbers.erase(i);
        else
            ++i;
    }
    if (!_renderHeld) {
        _inlineImages = std::move(next);
        Q_EMIT imagesChanged(_inlineImages, origin);
    }
}

// Observe only the bounded APC control header. Payload decoding and all live
// Kitty protocol state remain in Ghostty. This supplies deletion effects for
// placements whose text rows have already moved to MauiKit-owned history.
void GhosttyEmulation::observeImageByte(char byte)
{
    if (byte == '\030' || byte == '\032') {
        _imageCommandState = 0;
        _imageHeader.clear();
        _imageReplyActive = false;
        return;
    }
    switch (_imageCommandState) {
    case 0:
        if (byte == '\033') _imageCommandState = 1;
        break;
    case 1:
        _imageCommandState = byte == '_' ? 2 : byte == '\033' ? 1 : 0;
        break;
    case 2:
        _imageHeader.clear();
        _imageHeaderOverflow = false;
        _imageCommandBegun = false;
        _imagePayloadSeen = false;
        _imageValidatePayload = false;
        _imageValidateInitiation = false;
        _imagePayloadAccepted = true;
        _imageCommandState = byte == 'G' ? 3 : 0;
        break;
    case 3:
        if (byte == '\033') _imageCommandState = 5;
        else if (byte == ';') { beginImageCommand(); _imageCommandState = 4; }
        else if (_imageHeader.size() < 4096) _imageHeader.append(byte);
        else _imageHeaderOverflow = true;
        break;
    case 4:
        if (byte == '\033') _imageCommandState = 5;
        else validateImagePayloadByte(byte);
        break;
    case 5:
        if (byte == '\\' && !_imageHeaderOverflow) {
            beginImageCommand();
            _completedImageAccepted = finishImagePayload();
            _completedImageHeader = _imageHeader;
        }
        _imageCommandState = byte == '\033' ? 1 : 0;
        break;
    }
}

bool GhosttyEmulation::observeImageResponse(const QByteArray &response)
{
    if (!_imageReplyActive || !response.startsWith("\033_G") || !response.endsWith("\033\\"))
        return false;
    const qsizetype separator = response.indexOf(';');
    if (separator < 0)
        return false;
    const auto fields = imageFields(response.sliced(3, separator - 3));
    const bool success = response.sliced(separator + 1, response.size() - separator - 3) == "OK";
    _imageReplyReceived = true;
    _imageResponseId = fields.value('i').toUInt();
    _imageReplyFailed = !success;
    return _imageFilterReply && (_imageReplyQuiet == 2 || (_imageReplyQuiet == 1 && success));
}

void GhosttyEmulation::applyArchivedImageCommand()
{
    const QByteArray header = std::exchange(_completedImageHeader, QByteArray{});
    if (header.isEmpty())
        return;
    _imageReplyActive = false;
    if (!std::exchange(_completedImageAccepted, true))
        return;
    auto fields = imageFields(header);
    if (fields.isEmpty())
        return;
    const int screen = alternateScreen() ? 1 : 0;
    // Ghostty rejects mutually exclusive identifiers before touching a load.
    if (fields.value('i').toUInt() && fields.value('I').toUInt())
        return;
    const auto commandAction = fields.value('a', "t");
    const bool transmission = commandAction == "t" || commandAction == "T" || commandAction == "f";
    if (transmission && fields.value('t', "d") == "d") {
        // Header and payload acceptance were checked with Ghostty before
        // reaching here. A valid final chunk ends the load even when a quiet
        // size/format failure produces neither a reply nor a storage change.
        if (!_imageChunkHeader[screen].isEmpty()) {
            if (!(fields.value('i').toUInt() && fields.value('I').toUInt()))
                _imageChunkQuiet[screen] = _imageReplyQuiet;
            const auto continuation = fields;
            fields = imageFields(_imageChunkHeader[screen]);
            fields.insert('m', continuation.value('m', "0"));
        }
        if (imageControlValue(fields.value('m')) > 0 && !_imageReplyFailed) {
            if (_imageChunkHeader[screen].isEmpty())
                _imageChunkHeader[screen] = header;
            _imageChunkQuiet[screen] = _imageReplyQuiet;
            return;
        }
        if (!_imageReplyFailed || imageControlValue(fields.value('m')) == 0)
            _imageChunkHeader[screen].clear();
    } else if (transmission) {
        _imageChunkHeader[screen].clear();
    }
    const QByteArray selector = fields.value('d', "a").toLower();
    if (selector.size() != 1)
        return;
    QHash<char, quint32> values;
    for (auto i = fields.cbegin(); i != fields.cend(); ++i) {
        if (i.key() == 'a' || i.key() == 'd')
            continue;
        bool valid = false;
        quint32 value = 0;
        if (i.value().size() == 1 && ((i.value()[0] >= 'a' && i.value()[0] <= 'z') || (i.value()[0] >= 'A' && i.value()[0] <= 'Z'))) {
            value = quint8(i.value()[0]);
            valid = true;
        } else {
            value = (i.key() == 'z' || i.key() == 'H' || i.key() == 'V') ? quint32(i.value().toInt(&valid)) : i.value().toUInt(&valid);
        }
        if (!valid)
            return;
        values.insert(i.key(), value);
    }
    auto &pictures = _screenImages[screen];
    const QByteArray operation = fields.value('a', "t");
    GhosttyKittyGraphics storage = nullptr;
    ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &storage);
    if (operation == "t" || operation == "T") {
        const quint32 resolvedId = _imageResponseId ? _imageResponseId : values.value('i');
        const auto handle = storage ? ghostty_kitty_graphics_image(storage, resolvedId) : nullptr;
        uint32_t number = values.value('I');
        uint64_t generation = 0;
        if (handle) {
            ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_NUMBER, &number);
            ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_GENERATION, &generation);
        }
        if (handle && generation != _imageGenerationBefore) {
            QSet<ImagePlacementKey> removed;
            const quint32 id = resolvedId;
            for (const auto &picture : pictures) {
                if (picture.id == id)
                    removed.insert(placementKey(picture));
            }
            for (auto i = _imageParents[screen].cbegin(); i != _imageParents[screen].cend(); ++i) {
                if (i.key().image == id) removed.insert(i.key());
                if (i.value().image == id) removed.insert(i.value());
            }
            removeArchivedImagePlacements(removed);
            if (number) {
                auto &ids = _numberedImageIds[screen][number];
                ids.removeAll(id);
                ids.append(id);
            }
        }
        if (operation == "t")
            return;
    }
    if (operation == "p" || operation == "T") {
        uint64_t generation = 0;
        if (!storage || ghostty_kitty_graphics_get(storage, GHOSTTY_KITTY_GRAPHICS_DATA_GENERATION, &generation) != GHOSTTY_SUCCESS
            || generation == _imageStorageBefore)
            return;
        const auto current = storedPlacements(storage, _terminal, _storagePlacements, alternateScreen() ? 0 : _archivedLines, _cellSize);
        const auto counts = placementCounts(current);
        if (_imageReplyFailed)
            return;
        quint32 id = _imageResponseId ? _imageResponseId : values.value('i');
        quint32 rawPlacement = values.value('p');
        // A successful new placement adds exactly one storage key. This also
        // resolves I= and automatically assigned image IDs without guessing
        // Ghostty's private image-ID counter.
        bool added = false;
        for (auto i = counts.cbegin(); i != counts.cend(); ++i) {
            const quint32 candidateId = quint32(i.key() >> 32);
            const quint32 candidatePlacement = quint32(i.key());
            if (i.value() <= _imagePlacementCountsBefore.value(i.key())
                || (id && candidateId != id)
                || (values.value('p') && candidatePlacement != values.value('p')))
                continue;
            uint32_t number = 0;
            const auto handle = ghostty_kitty_graphics_image(storage, candidateId);
            if (values.value('I') && (!handle
                || ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_NUMBER, &number) != GHOSTTY_SUCCESS
                || number != values.value('I')))
                continue;
            id = candidateId;
            rawPlacement = candidatePlacement;
            added = true;
            break;
        }
        if (!id && values.value('I')) {
            const auto ids = _numberedImageIds[screen].value(values.value('I'));
            if (!ids.isEmpty())
                id = ids.back();
        }
        if (!id || (!added && (!rawPlacement || !counts.contains((quint64(id) << 32) | rawPlacement))))
            return;
        const ImagePlacementKey child{id, rawPlacement, !values.value('p')};
        _liveImagePlacements[screen].insert(child);
        // Refresh the authoritative live set before choosing an omitted Q=.
        // Archived parents are deliberately absent from this set.
        _liveImagePlacements[screen] = survivingPlacements(_liveImagePlacements[screen], counts);
        _imageParents[screen].remove(child);
        if (values.value('P')) {
            ImagePlacementKey parent;
            if (values.value('Q'))
                parent = {values.value('P'), values.value('Q'), false};
            for (const auto &candidate : _liveImagePlacements[screen]) {
                if (candidate.image != values.value('P')
                    || (values.value('Q') && (candidate.anonymous || candidate.placement != values.value('Q'))))
                    continue;
                if (!parent || (parent.anonymous && !candidate.anonymous)
                    || (parent.anonymous == candidate.anonymous && candidate.placement < parent.placement))
                    parent = candidate;
            }
            if (parent)
                _imageParents[screen].insert(child, parent);
        } else {
            _imageParents[screen].remove(child);
        }
        // Storage getters expose geometry even for placements that have no
        // viewport position. Match the command's parameters to disambiguate
        // equal raw IDs in the two namespaces, then retain its known tag.
        const auto entry = std::find_if(current.cbegin(), current.cend(), [&](const auto &candidate) {
            if (candidate.image.id != id || candidate.image.storagePlacement != rawPlacement
                || candidate.virtualPlacement != bool(values.value('U')) || candidate.image.z != qint32(values.value('z')))
                return false;
            for (char field : {'x', 'y', 'w', 'h', 'c', 'r'}) {
                if (candidate.parameters.value(field) != values.value(field))
                    return false;
            }
            const QPoint offset(_cellSize.width() > 0 ? std::min(values.value('X'), quint32(_cellSize.width() - 1)) : 0,
                                _cellSize.height() > 0 ? std::min(values.value('Y'), quint32(_cellSize.height() - 1)) : 0);
            return candidate.image.offset == offset;
        });
        ImagePlacementInfo info;
        if (entry != current.cend())
            info.image = entry->image;
        info.image.id = id;
        info.image.placement = values.value('p');
        info.image.storagePlacement = rawPlacement;
        info.image.storagePlacementAnonymous = child.anonymous;
        info.image.placementResolved = true;
        info.image.kind = values.value('U') ? GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_VIRTUAL
            : values.value('P') ? GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_RELATIVE : GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_FIXED;
        info.image.cellSize = _cellSize;
        if (info.image.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_FIXED) {
            info.image.column = _imageCursorBefore.x();
            info.image.line = (screen ? 0 : _archivedLines) + _imageCursorBefore.y();
        }
        info.parentOffset = QPoint(qint32(values.value('H')), qint32(values.value('V')));
        _imagePlacementInfo[screen].insert(child, info);
        // Capture accepted placements before later bytes in this same PTY read
        // can scroll their anchors out of Ghostty's retained rows.
        if (ghostty_render_state_update(_renderState, _terminal) == GHOSTTY_SUCCESS)
            updateInlineImages();
        return;
    }
    if (operation != "d")
        return;
    const qint64 origin = alternateScreen() ? 0 : _archivedLines;
    const char action = selector[0];
    uint16_t cursorX = 0, cursorY = 0;
    ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_CURSOR_X, &cursorX);
    ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_CURSOR_Y, &cursorY);
    const auto numbered = _numberedImageIds[screen].value(values.value('I'));
    const quint32 numberedId = numbered.isEmpty() ? 0 : numbered.back();
    const auto selected = [&](const TerminalImage &picture) {
        if (action == 'i' || action == 'n')
            return picture.id == (action == 'i' ? values.value('i') : numberedId)
                && (!values.value('p') || (picture.placementResolved
                    ? !picture.storagePlacementAnonymous && picture.storagePlacement == values.value('p')
                    : picture.placement == values.value('p')));
        if (action == 'r')
            return picture.id >= values.value('x') && picture.id <= values.value('y');
        if (picture.cellSize.isEmpty())
            return false;
        const qint64 rows = (qint64(picture.offset.y()) + picture.size.height() + picture.cellSize.height() - 1) / picture.cellSize.height();
        const int columns = (picture.offset.x() + picture.size.width() + picture.cellSize.width() - 1) / picture.cellSize.width();
        const qint64 bottom = picture.line + rows;
        // Ghostty's rect() excludes virtual and relative placements. Only
        // fixed anchors participate in direct geometric deletions.
        const bool geometric = picture.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_FIXED;
        const auto contains = [&](qint64 x, qint64 y) {
            return geometric && x >= picture.column && x < picture.column + columns && y >= picture.line && y < bottom;
        };
        switch (action) {
        case 'a': return picture.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_FIXED && picture.line < origin + imageSize().height() && bottom > origin;
        case 'z': return picture.kind != GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_VIRTUAL
            && picture.z == qint32(values.value('z'));
        case 'x': return geometric && values.value('x') && qint64(values.value('x')) - 1 >= picture.column
            && qint64(values.value('x')) - 1 < picture.column + columns;
        case 'y': return geometric && values.value('y') && origin + values.value('y') - 1 >= picture.line
            && origin + values.value('y') - 1 < bottom;
        case 'p':
        case 'q': return values.value('x') && values.value('y')
            && contains(qint64(values.value('x')) - 1, origin + values.value('y') - 1)
            && (action != 'q' || picture.z == qint32(values.value('z')));
        case 'c': return contains(cursorX, origin + cursorY);
        default: return false;
        }
    };
    QSet<ImagePlacementKey> removed;
    for (const auto &picture : pictures) {
        if (selected(picture))
            removed.insert(placementKey(picture));
    }
    for (auto i = _imagePlacementInfo[screen].cbegin(); i != _imagePlacementInfo[screen].cend(); ++i) {
        if (selected(i->image))
            removed.insert(i.key());
    }
    // Parents can be outside the captured viewport while a descendant remains
    // visible. Include those dependency keys for ID/range deletions too.
    for (auto i = _imageParents[screen].cbegin(); i != _imageParents[screen].cend(); ++i) {
        for (const auto &key : {i.key(), i.value()}) {
            TerminalImage identity;
            identity.id = key.image;
            identity.placement = key.anonymous ? 0 : key.placement;
            if ((action == 'i' || action == 'n' || action == 'r') && selected(identity))
                removed.insert(key);
        }
    }
    removeArchivedImagePlacements(removed);
}

void GhosttyEmulation::beginImageCommand()
{
    if (_imageCommandBegun)
        return;
    _imageCommandBegun = true;
    _imageStorageBefore = 0;
    _imageGenerationBefore = 0;
    _imageResponseId = 0;
    _imageReplyFailed = false;
    _imageReplyReceived = false;
    _imageReplyActive = false;
    _imageFilterReply = false;
    _imagePlacementCountsBefore.clear();
    if (_imageHeaderOverflow)
        return;
    GhosttyKittyGraphics storage = nullptr;
    ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &storage);
    if (!storage)
        return;
    ghostty_kitty_graphics_get(storage, GHOSTTY_KITTY_GRAPHICS_DATA_GENERATION, &_imageStorageBefore);
    _imagePlacementCountsBefore = placementCounts(storedPlacements(storage, _terminal, _storagePlacements, alternateScreen() ? 0 : _archivedLines, _cellSize));
    uint16_t x = 0, y = 0;
    ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_CURSOR_X, &x);
    ghostty_terminal_get(_terminal, GHOSTTY_TERMINAL_DATA_CURSOR_Y, &y);
    _imageCursorBefore = QPoint(x, y);
    const auto fields = imageFields(_imageHeader);
    const int screen = alternateScreen() ? 1 : 0;
    const auto operation = fields.value('a', "t");
    const bool transmission = operation == "t" || operation == "T" || operation == "f";
    if (transmission || operation == "p") {
        _imagePayloadAccepted = validateImageHeader();
        if (!_imagePayloadAccepted)
            return;
    }
    // Validate chunk payloads with the same library. A parser-rejected final
    // chunk leaves the load pending; an accepted final chunk retires it even
    // when the image itself fails validation and q=2 suppresses the error.
    _imageValidatePayload = operation == "d"
        || (transmission && fields.value('t', "d") == "d"
            && (imageControlValue(fields.value('m')) > 0 || !_imageChunkHeader[screen].isEmpty()));
    _imageValidateInitiation = transmission && fields.value('t', "d") == "d"
        && imageControlValue(fields.value('m')) > 0 && _imageChunkHeader[screen].isEmpty()
        && !imageControlValue(fields.value('i')) && !imageControlValue(fields.value('I'));
    const auto startingFields = transmission && fields.value('t', "d") == "d" && !_imageChunkHeader[screen].isEmpty()
        ? imageFields(_imageChunkHeader[screen]) : fields;
    const quint32 id = startingFields.value('i').toUInt();
    const auto handle = ghostty_kitty_graphics_image(storage, id);
    if (handle)
        ghostty_kitty_graphics_image_get(handle, GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_GENERATION, &_imageGenerationBefore);
    if (fields.isEmpty() || (!transmission && operation != "p"))
        return;
    const quint32 quiet = imageControlValue(fields.value('q'));
    // Ghostty accepts every q>=2 as silent. Clamp before storing in an int,
    // including the full uint32 range accepted by its control parser.
    _imageReplyQuiet = quiet >= 2 ? 2 : int(quiet);
    if (!quiet && transmission && fields.value('t', "d") == "d" && !_imageChunkHeader[screen].isEmpty())
        _imageReplyQuiet = _imageChunkQuiet[screen];
    _imageReplyActive = true;
    const bool numbered = startingFields.value('I').toUInt() && startingFields.value('a', "t") != "f";
    const bool explicitChunk = transmission && fields.value('t', "d") == "d"
        && imageControlValue(startingFields.value('i'))
        && (imageControlValue(fields.value('m')) > 0 || !_imageChunkHeader[screen].isEmpty());
    const bool observeReply = numbered || explicitChunk;
    _imageFilterReply = observeReply;
    if (quiet && observeReply) {
        // Observe load-initiation errors for explicit-ID chunks as well as
        // resolved IDs for numbered commands. Only the bounded header is
        // replayed; payload bytes are never buffered here.
        // The PTY callback applies the original (including inherited) quiet
        // mode, so applications see exactly their requested responses.
        QByteArray normalized;
        for (const auto &field : _imageHeader.split(',')) {
            if (!field.startsWith("q=")) {
                if (!normalized.isEmpty()) normalized += ',';
                normalized += field;
            }
        }
        if (!normalized.isEmpty()) normalized += ',';
        normalized += "q=0";
        QByteArray replay("\030\033_G");
        replay += normalized;
        if (_imageCommandState == 5)
            replay += '\033';
        ghostty_terminal_vt_write(_terminal, reinterpret_cast<const uint8_t *>(replay.constData()), replay.size());
    }
}

bool GhosttyEmulation::validateImageHeader()
{
    if (!_imageVerifier && ghostty_terminal_new(nullptr, &_imageVerifier, 1, 1) != GHOSTTY_SUCCESS)
        return false;
    const uint8_t cancel = 0x18;
    ghostty_terminal_vt_write(_imageVerifier, &cancel, 1);
    ghostty_terminal_reset(_imageVerifier);
    bool accepted = false;
    const auto reply = +[](GhosttyTerminal, void *context, const uint8_t *bytes, size_t length) {
        const auto response = QByteArray::fromRawData(reinterpret_cast<const char *>(bytes), qsizetype(length));
        if (response.startsWith("\033_Gi=1") && response.endsWith("\033\\"))
            *static_cast<bool *>(context) = true;
    };
    if (ghostty_terminal_set(_imageVerifier, GHOSTTY_TERMINAL_OPT_USERDATA, &accepted) != GHOSTTY_SUCCESS)
        return false;
    if (ghostty_terminal_set(_imageVerifier, GHOSTTY_TERMINAL_OPT_WRITE_PTY, reinterpret_cast<const void *>(reply)) != GHOSTTY_SUCCESS) {
        ghostty_terminal_set(_imageVerifier, GHOSTTY_TERMINAL_OPT_USERDATA, nullptr);
        return false;
    }
    // Preserve the original action and header so action-specific parsing
    // (including compression and medium) runs in this very library build.
    // A disposable ID and an empty, final payload guarantee a reply after
    // dispatch, even when image validation fails. No reply means the parser
    // rejected the command. The probe never receives the real image payload.
    const QByteArray probe = "\033_G" + _imageHeader + ",i=1,I=0,q=0,m=0;\033\\";
    ghostty_terminal_vt_write(_imageVerifier, reinterpret_cast<const uint8_t *>(probe.constData()), probe.size());
    ghostty_terminal_set(_imageVerifier, GHOSTTY_TERMINAL_OPT_WRITE_PTY, nullptr);
    ghostty_terminal_set(_imageVerifier, GHOSTTY_TERMINAL_OPT_USERDATA, nullptr);
    return accepted;
}

bool GhosttyEmulation::beginImagePayloadValidation()
{
    _imagePayloadSeen = true;
    if (!_imageVerifier && ghostty_terminal_new(nullptr, &_imageVerifier, 1, 1) != GHOSTTY_SUCCESS)
        return false;
    const uint8_t cancel = 0x18;
    ghostty_terminal_vt_write(_imageVerifier, &cancel, 1);
    ghostty_terminal_reset(_imageVerifier);
    if (ghostty_terminal_resize(_imageVerifier, 1, 1, 1, 1) != GHOSTTY_SUCCESS
        || ghostty_terminal_set(_imageVerifier, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_STORAGE_LIMIT, &PixelBudget) != GHOSTTY_SUCCESS)
        return false;
    if (_imageValidateInitiation) {
        // Replay the actual first chunk privately under a disposable ID. Its
        // payload is streamed through this very library; no second decoder
        // or buffer is introduced in the frontend.
        const QByteArray probe = "\033_G" + _imageHeader + ",i=1,I=0,q=0;";
        ghostty_terminal_vt_write(_imageVerifier, reinterpret_cast<const uint8_t *>(probe.constData()), probe.size());
        return true;
    }
    // A decoded deletion removes the sentinel; a rejected Base64 payload
    // leaves it in storage. Use the same decoder as the main terminal.
    const QByteArray seed("\033_Ga=T,f=32,s=1,v=1,i=1,p=1,C=1;AAAA/w==\033\\\033_Ga=d,d=I,i=1;");
    ghostty_terminal_vt_write(_imageVerifier, reinterpret_cast<const uint8_t *>(seed.constData()), seed.size());
    GhosttyKittyGraphics storage = nullptr;
    return ghostty_terminal_get(_imageVerifier, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &storage) == GHOSTTY_SUCCESS
        && storage && ghostty_kitty_graphics_image(storage, 1);
}

void GhosttyEmulation::validateImagePayloadByte(char byte)
{
    if (!_imagePayloadAccepted || !_imageValidatePayload)
        return;
    if (!_imagePayloadSeen && !beginImagePayloadValidation()) {
        _imagePayloadAccepted = false;
        return;
    }
    ghostty_terminal_vt_write(_imageVerifier, reinterpret_cast<const uint8_t *>(&byte), 1);
}

bool GhosttyEmulation::finishImagePayload()
{
    if (!_imagePayloadAccepted)
        return false;
    // Empty first chunks can still be rejected during load initialization.
    if (!_imagePayloadSeen && _imageValidateInitiation && !beginImagePayloadValidation())
        return false;
    if (!_imagePayloadSeen)
        return true;
    const uint8_t terminator[] = {0x1b, '\\'};
    ghostty_terminal_vt_write(_imageVerifier, terminator, sizeof(terminator));
    if (_imageValidateInitiation) {
        // A pending load consumes this as its continuation, retaining ID 1.
        // If the first chunk was rejected, it starts a new image with ID 2.
        // The distinction does not depend on either transfer emitting a reply
        // or on the continued image passing its final pixel validation.
        const QByteArray marker("\033_Ga=t,f=32,s=1,v=1,i=2,m=0,q=0;AAAA/w==\033\\");
        ghostty_terminal_vt_write(_imageVerifier, reinterpret_cast<const uint8_t *>(marker.constData()), marker.size());
    }
    GhosttyKittyGraphics storage = nullptr;
    return ghostty_terminal_get(_imageVerifier, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &storage) == GHOSTTY_SUCCESS
        && storage && !ghostty_kitty_graphics_image(storage, _imageValidateInitiation ? 2 : 1);
}

void GhosttyEmulation::removeArchivedImagePlacements(QSet<ImagePlacementKey> removed)
{
    const int screen = alternateScreen() ? 1 : 0;
    auto &parents = _imageParents[screen];
    bool added;
    do {
        added = false;
        for (auto i = parents.cbegin(); i != parents.cend(); ++i) {
            if (removed.contains(i.value()) && !removed.contains(i.key())) {
                removed.insert(i.key());
                added = true;
            }
        }
    } while (added);
    auto &pictures = _screenImages[screen];
    pictures.erase(std::remove_if(pictures.begin(), pictures.end(), [&](const auto &picture) {
        return removed.contains(placementKey(picture));
    }), pictures.end());
    for (const auto &key : removed) {
        parents.remove(key);
        _liveImagePlacements[screen].remove(key);
        _imagePlacementInfo[screen].remove(key);
    }
}

void GhosttyEmulation::discardImageHistoryPlacements()
{
    if (alternateScreen())
        return;
    QSet<ImagePlacementKey> removed;
    const auto &metadata = _imagePlacementInfo[0];
    for (auto i = metadata.cbegin(); i != metadata.cend(); ++i) {
        if (i->image.kind == GHOSTTY_RENDER_STATE_KITTY_PLACEMENT_KIND_FIXED && i->image.line < _archivedLines)
            removed.insert(i.key());
    }
    bool changed;
    do {
        changed = false;
        for (auto i = _imageParents[0].cbegin(); i != _imageParents[0].cend(); ++i) {
            if (removed.contains(i.value()) && !removed.contains(i.key())) {
                removed.insert(i.key());
                changed = true;
            }
        }
    } while (changed);
    for (const auto &key : removed) {
        _liveImagePlacements[0].remove(key);
        _imagePlacementInfo[0].remove(key);
    }
    // The archive still owns its snapshots and dependency graph. Only live
    // storage identities are retired here, matching Ghostty's eraseHistory.
}
