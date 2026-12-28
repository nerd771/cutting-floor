// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "imageio.h"

#include <QHash>
#include <QList>
#include <QMutex>
#include <QString>
#include <cstddef>

namespace cf {

// Thread-safe LRU cache of decoded proxy frames. File mtime + size are checked
// on lookup so stale entries are never served after a file was overwritten.
class FrameCache {
public:
    explicit FrameCache(size_t capacity = 12);

    bool get(const QString& path, LoadedFrame& out);
    void put(const QString& path, const LoadedFrame& frame);
    void remove(const QString& path);
    void clear();
    size_t size() const;
    size_t capacity() const;

private:
    struct Stamp {
        qint64 mtimeMs = -1;
        qint64 size = -1;
        bool operator==(const Stamp& o) const { return mtimeMs == o.mtimeMs && size == o.size; }
    };
    struct Entry {
        QString key;
        Stamp stamp;
        LoadedFrame frame;
    };

    static QString normalise(const QString& path);
    static Stamp stampFor(const QString& path);

    mutable QMutex m_mutex;
    size_t m_capacity;
    QHash<QString, Entry> m_map;
    QList<QString> m_order; // most recently used at the front
};

} // namespace cf
