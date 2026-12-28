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
// Callers pick a capacity suited to the machine's RAM (active frame + nearby
// neighbours); setCapacity() shrinks the cache immediately when needed.
class FrameCache {
public:
    explicit FrameCache(size_t capacity = 12);

    bool get(const QString& path, LoadedFrame& out);
    bool has(const QString& path);
    void put(const QString& path, LoadedFrame frame);
    void remove(const QString& path);
    void clear();
    void setCapacity(size_t capacity);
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
    struct Probe {
        QString key;
        Stamp stamp;
    };

    static Probe probe(const QString& path);

    mutable QMutex m_mutex;
    size_t m_capacity;
    QHash<QString, Entry> m_map;
    QList<QString> m_order; // most recently used at the front
};

} // namespace cf
