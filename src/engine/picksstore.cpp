// SPDX-License-Identifier: GPL-3.0-or-later
#include "picksstore.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSaveFile>
#include <QStandardPaths>

#include <utility>

namespace cf {

namespace {

constexpr int kPicksFormatVersion = 1;
constexpr qint64 kMaxPicksFileBytes = 32 * 1024 * 1024; // sanity cap

QString resolveFilePath(const QString& path)
{
    if (path.isEmpty())
        return {};
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

} // namespace

QString PicksStore::defaultFilePath()
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (base.isEmpty())
        return {};
    return QDir(base).filePath(QStringLiteral("cutting-floor/picks.json"));
}

PicksStore::PicksStore(const QString& filePath)
    : m_filePath(filePath.trimmed().isEmpty() ? defaultFilePath() : filePath)
{
}

QString PicksStore::normalise(const QString& path)
{
    if (path.isEmpty() || path.trimmed().isEmpty())
        return {};
    return resolveFilePath(path);
}

bool PicksStore::load()
{
    m_picks.clear();

    const QString path = resolveFilePath(m_filePath);
    if (path.isEmpty())
        return false;

    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile())
        return false;
    if (fi.size() > kMaxPicksFileBytes)
        return false;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray data = file.read(kMaxPicksFileBytes + 1);
    file.close();
    if (data.size() > kMaxPicksFileBytes)
        return false;

    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return false;

    const QJsonObject root = doc.object();
    if (root.contains(QStringLiteral("version")) && !root.value(QStringLiteral("version")).isDouble())
        return false;

    const QJsonValue picksValue = root.value(QStringLiteral("picks"));
    if (!picksValue.isArray())
        return false;

    const QJsonArray picksArray = picksValue.toArray();
    m_picks.reserve(picksArray.size());
    for (const QJsonValue& value : picksArray) {
        if (!value.isString())
            continue;
        const QString normalised = normalise(value.toString());
        if (!normalised.isEmpty())
            m_picks.insert(normalised);
    }
    return true;
}

bool PicksStore::save() const
{
    const QString path = resolveFilePath(m_filePath);
    if (path.isEmpty())
        return false;

    const QFileInfo fi(path);
    if (fi.exists() && fi.isDir())
        return false;

    const QString parentPath = fi.absolutePath();
    if (parentPath.isEmpty())
        return false;
    const QFileInfo parentInfo(parentPath);
    if (parentInfo.exists() && !parentInfo.isDir())
        return false;
    if (!parentInfo.exists() && !QDir().mkpath(parentPath))
        return false;

    QJsonArray picksArray;
    const QStringList sorted = sortedPicks();
    for (const QString& pick : sorted)
        picksArray.append(pick);

    QJsonObject root;
    root.insert(QStringLiteral("version"), kPicksFormatVersion);
    root.insert(QStringLiteral("picks"), picksArray);
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);

    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    if (file.write(payload) != payload.size()) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

bool PicksStore::isPicked(const QString& path) const
{
    const QString normalised = normalise(path);
    return !normalised.isEmpty() && m_picks.contains(normalised);
}

bool PicksStore::setPicked(const QString& path, bool picked)
{
    const QString normalised = normalise(path);
    if (normalised.isEmpty())
        return false;
    if (picked) {
        if (m_picks.contains(normalised))
            return false;
        m_picks.insert(normalised);
        return true;
    }
    return m_picks.remove(normalised);
}

bool PicksStore::toggle(const QString& path)
{
    const QString normalised = normalise(path);
    if (normalised.isEmpty())
        return false;
    if (m_picks.contains(normalised)) {
        m_picks.remove(normalised);
        return true;
    }
    m_picks.insert(normalised);
    return true;
}

bool PicksStore::setPicks(const QSet<QString>& picks)
{
    QSet<QString> next;
    next.reserve(picks.size());
    for (const QString& pick : picks) {
        const QString normalised = normalise(pick);
        if (!normalised.isEmpty())
            next.insert(normalised);
    }
    if (next == m_picks)
        return false;
    m_picks = std::move(next);
    return true;
}

int PicksStore::countInPaths(const QStringList& paths) const
{
    int count = 0;
    for (const QString& path : paths) {
        const QString normalised = normalise(path);
        if (!normalised.isEmpty() && m_picks.contains(normalised))
            ++count;
    }
    return count;
}

int PicksStore::clearPaths(const QStringList& paths)
{
    int removed = 0;
    for (const QString& path : paths) {
        const QString normalised = normalise(path);
        if (!normalised.isEmpty() && m_picks.remove(normalised))
            ++removed;
    }
    return removed;
}

QStringList PicksStore::sortedPicks() const
{
    QStringList out;
    out.reserve(m_picks.size());
    for (const QString& pick : m_picks)
        out.append(pick);
    out.sort(Qt::CaseSensitive);
    return out;
}

} // namespace cf
