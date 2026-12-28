// SPDX-License-Identifier: GPL-3.0-or-later
#include "framecache.h"

#include <QDir>
#include <QFileInfo>
#include <QMutexLocker>

#include <utility>

namespace cf {

FrameCache::FrameCache(size_t capacity)
    : m_capacity(capacity)
{
}

// Single QFileInfo per lookup supplies both the canonical cache key and the
// mtime/size stamp (QFileInfo caches its metadata internally, so this is one
// stat instead of the old two-QFileInfo / two-stat sequence).
FrameCache::Probe FrameCache::probe(const QString& path)
{
    Probe p;
    if (path.isEmpty())
        return p;
    const QFileInfo fi(path);
    // Prefer the canonical path (resolves symlinks / relative segments) when
    // the file exists so the same file is always the same cache key.
    const QString canonical = fi.canonicalFilePath();
    if (!canonical.isEmpty())
        p.key = canonical;
    else {
        const QString absolute = fi.absoluteFilePath();
        p.key = QDir::cleanPath(absolute.isEmpty() ? path : absolute);
    }
    if (fi.exists() && fi.isFile()) {
        p.stamp.mtimeMs = fi.lastModified().toMSecsSinceEpoch();
        p.stamp.size = fi.size();
    }
    return p;
}

bool FrameCache::get(const QString& path, LoadedFrame& out)
{
    const Probe p = probe(path);
    if (p.key.isEmpty())
        return false;

    QMutexLocker locker(&m_mutex);
    auto it = m_map.find(p.key);
    if (it == m_map.end())
        return false;
    if (!(it->stamp == p.stamp)) {
        // File was overwritten (or removed): never serve the stale frame.
        m_order.removeAll(p.key);
        m_map.erase(it);
        return false;
    }
    m_order.removeAll(p.key);
    m_order.prepend(p.key);
    out = it->frame;
    return true;
}

bool FrameCache::has(const QString& path)
{
    const Probe p = probe(path);
    if (p.key.isEmpty())
        return false;

    QMutexLocker locker(&m_mutex);
    auto it = m_map.find(p.key);
    if (it == m_map.end())
        return false;
    if (!(it->stamp == p.stamp)) {
        m_order.removeAll(p.key);
        m_map.erase(it);
        return false;
    }
    return true;
}

void FrameCache::put(const QString& path, LoadedFrame frame)
{
    const Probe p = probe(path);
    if (p.key.isEmpty())
        return;

    QMutexLocker locker(&m_mutex);
    if (m_capacity == 0)
        return;

    Entry entry;
    entry.key = p.key;
    entry.stamp = p.stamp;
    entry.frame = std::move(frame);
    auto existing = m_map.find(p.key);
    if (existing != m_map.end()) {
        m_order.removeAll(p.key);
        m_map.erase(existing);
    }
    m_map.insert(p.key, std::move(entry));
    m_order.prepend(p.key);

    while (static_cast<size_t>(m_order.size()) > m_capacity) {
        const QString victim = m_order.takeLast();
        m_map.remove(victim);
    }
}

void FrameCache::remove(const QString& path)
{
    const QString key = probe(path).key;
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

void FrameCache::setCapacity(size_t capacity)
{
    QMutexLocker locker(&m_mutex);
    m_capacity = capacity;
    while (static_cast<size_t>(m_order.size()) > m_capacity) {
        const QString victim = m_order.takeLast();
        m_map.remove(victim);
    }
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
