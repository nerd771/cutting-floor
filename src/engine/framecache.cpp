// SPDX-License-Identifier: GPL-3.0-or-later
#include "framecache.h"

#include <QDir>
#include <QFileInfo>
#include <QMutexLocker>

#include <algorithm>

namespace cf {

FrameCache::FrameCache(size_t capacity)
    : m_capacity(capacity)
{
}

QString FrameCache::normalise(const QString& path)
{
    if (path.isEmpty())
        return QString();
    const QFileInfo fi(path);
    // Prefer the canonical path (resolves symlinks / relative segments) when
    // the file exists so the same file is always the same cache key.
    const QString canonical = fi.canonicalFilePath();
    if (!canonical.isEmpty())
        return canonical;
    const QString absolute = fi.absoluteFilePath();
    return QDir::cleanPath(absolute.isEmpty() ? path : absolute);
}

FrameCache::Stamp FrameCache::stampFor(const QString& path)
{
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile())
        return Stamp{};
    Stamp s;
    s.mtimeMs = fi.lastModified().toMSecsSinceEpoch();
    s.size = fi.size();
    return s;
}

bool FrameCache::get(const QString& path, LoadedFrame& out)
{
    const QString key = normalise(path);
    if (key.isEmpty())
        return false;
    const Stamp current = stampFor(path);

    QMutexLocker locker(&m_mutex);
    auto it = m_map.find(key);
    if (it == m_map.end())
        return false;
    if (!(it->stamp == current)) {
        // File was overwritten (or removed): never serve the stale frame.
        m_order.removeAll(key);
        m_map.erase(it);
        return false;
    }
    m_order.removeAll(key);
    m_order.prepend(key);
    out = it->frame;
    return true;
}

void FrameCache::put(const QString& path, const LoadedFrame& frame)
{
    const QString key = normalise(path);
    if (key.isEmpty())
        return;
    Stamp stamp = stampFor(path);

    QMutexLocker locker(&m_mutex);
    if (m_capacity == 0)
        return;

    Entry entry;
    entry.key = key;
    entry.stamp = stamp;
    entry.frame = frame;
    m_map.insert(key, entry);
    m_order.removeAll(key);
    m_order.prepend(key);

    while (static_cast<size_t>(m_order.size()) > m_capacity) {
        const QString victim = m_order.takeLast();
        m_map.remove(victim);
    }
}

void FrameCache::remove(const QString& path)
{
    const QString key = normalise(path);
    if (key.isEmpty())
        return;
    QMutexLocker locker(&m_mutex);
    m_map.remove(key);
    m_order.removeAll(key);
}

void FrameCache::clear()
{
    QMutexLocker locker(&m_mutex);
    m_map.clear();
    m_order.clear();
}

size_t FrameCache::size() const
{
    QMutexLocker locker(&m_mutex);
    return static_cast<size_t>(m_map.size());
}

size_t FrameCache::capacity() const
{
    QMutexLocker locker(&m_mutex);
    return m_capacity;
}

} // namespace cf
